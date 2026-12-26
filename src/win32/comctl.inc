/* comctl32's window classes (included by user32.c): toolbar, status bar, rebar, progress
 * bar, trackbar, up-down, tab control and list view (report and list modes), plus quiet
 * windows for tooltips and the rarer classes so that creating them succeeds. Each keeps its
 * state in w->cc; notifications go to the parent as WM_NOTIFY or WM_COMMAND/WM_xSCROLL. */

#ifndef LOWORD
#define LOWORD(v) ((WORD)((uintptr_t)(v) & 0xFFFF))
#define HIWORD(v) ((WORD)(((uintptr_t)(v) >> 16) & 0xFFFF))
#endif
static int clampi(int v, int lo, int hi);
typedef struct { uintptr_t hwnd, id; UINT code; } NMHDR32;
/* WM_NOTIFY to the parent. From the program's own task it is sent at once; from the window
 * manager's (mouse and keys) a copy is queued and the program's message loop delivers it
 * (WM_CC_NOTIFY to the control), since the parent's window procedure must run in the program. */
#define WM_CC_NOTIFY 0x7F01
static LRESULT notify_parent_sz(w32win_t *w, int code, NMHDR32 *nm, size_t size) {
    if (!w->parent) return 0;
    nm->hwnd = (uintptr_t)w; nm->id = w->id; nm->code = (UINT)code;
    if (w32_cur() == w->proc) return send(w->parent, 0x4E, w->id, (LPARAM)nm);
    void *copy = kmalloc(size); memcpy(copy, nm, size);
    w32_post(w->proc, (uintptr_t)w, WM_CC_NOTIFY, size, (LPARAM)copy);
    return 0;
}
static void cc_text_in(w32win_t *w, const void *s, bool wide, char *out, int cap) {
    out[0] = 0;
    if (!s || (uintptr_t)s < 0x10000 || (intptr_t)s == -1) return;
    if (wide) { const WCHAR *ws = s; int i = 0; for (; ws[i] && i < cap - 1; i++) out[i] = ws[i] < 256 ? (char)ws[i] : '?'; out[i] = 0; }
    else strlcpy(out, s, cap);
}
static void cc_text_out(const char *s, void *dst, int cap, bool wide) {
    if (!dst || cap <= 0) return;
    if (wide) { WCHAR *w = dst; int i = 0; for (; s[i] && i < cap - 1; i++) w[i] = (uint8_t)s[i]; w[i] = 0; } else strlcpy(dst, s, cap);
}

/* ================================================================ toolbar */
typedef struct { int bmp, id; uint8_t state, style; uintptr_t data; char text[64]; } tbbtn_t;
typedef struct { tbbtn_t *b; int n, cap; HANDLE il; gdiobj_t *bitmap; int bmpw, bmph, btnw, btnh; char strings[32][64]; int nstr; int hot, pressed; DWORD exstyle; HANDLE tooltips; int indent, rows, maxtextrows, padding; } tb_t;
static tb_t *TB(w32win_t *w) { if (!w->cc) { tb_t *t = kzalloc(sizeof *t); t->bmpw = 16; t->bmph = 16; t->hot = t->pressed = -1; t->rows = 1; t->maxtextrows = 1; t->padding = 2; w->cc = t; } return w->cc; }
static int tb_btn_w(w32win_t *w, tb_t *t, tbbtn_t *b) {
    if (b->style & 1) return 8;                                    /* TBSTYLE_SEP */
    int f = ctl_font(w), tw = b->text[0] && (w->style & 0x1000) ? text_width(f, b->text) + 8 : 0;   /* TBSTYLE_LIST: text beside */
    int base = t->btnw ? t->btnw : t->bmpw + 8;
    if (b->text[0] && !(w->style & 0x1000)) base = MAX(base, text_width(f, b->text) + 10);
    return base + tw;
}
static int tb_height(w32win_t *w, tb_t *t) {
    int h = t->btnh ? t->btnh : t->bmph + 7;
    for (int i = 0; i < t->n; i++) if (t->b[i].text[0] && !(w->style & 0x1000)) { h = MAX(h, t->bmph + font_height(ctl_font(w)) + 8); break; }
    return h;
}
static void tb_layout(w32win_t *w) {
    tb_t *t = TB(w);
    if (w->parent && !(w->style & 0x3)) {                          /* CCS_TOP unless CCS_NORESIZE/CCS_NOPARENTALIGN... keep at the top */
        w32win_t *p = w->parent;
        if (!(w->style & 4) && !(w->style & 8)) { w->x = 0; w->y = (w->style & 3) == 3 ? p->h - tb_height(w, t) - 4 : 0; w->w = p->w; }
        if (!(w->style & 4)) w->h = tb_height(w, t) + 4;
    }
}
static int tb_index_at(w32win_t *w, int x, int y) {
    tb_t *t = TB(w); int cx = 2;
    for (int i = 0; i < t->n; i++) { if (t->b[i].state & 8) continue; int bw = tb_btn_w(w, t, &t->b[i]); if (x >= cx && x < cx + bw && y >= 2 && y < 2 + tb_height(w, t)) return i; cx += bw; }
    return -1;
}
static void tb_draw_image(w32win_t *w, tb_t *t, tbbtn_t *b, canvas_t *s, int x, int y, bool disabled) {
    if (b->bmp < 0) return;
    imglist_t *l = IL(t->il);
    if (l && b->bmp < l->n) {
        for (int yy = 0; yy < l->cy; yy++) for (int xx = 0; xx < l->cx; xx++) {
            uint32_t p = l->strip->px[(size_t)yy * l->strip->stride + b->bmp * l->cx + xx];
            if (p >> 24) put_pixel(s, x + xx, y + yy, disabled ? mix(p, T.face, 160) : p);
        }
        return;
    }
    if (t->bitmap && t->bitmap->bmp) {                             /* TB_ADDBITMAP: a strip, light gray (192,192,192) is transparent */
        canvas_t *c = t->bitmap->bmp;
        for (int yy = 0; yy < t->bmph && yy < c->h; yy++) for (int xx = 0; xx < t->bmpw; xx++) {
            int sx = b->bmp * t->bmpw + xx; if (sx >= c->w) break;
            uint32_t p = c->px[(size_t)yy * c->stride + sx];
            if ((p & 0xFFFFFF) == 0xC0C0C0 || (p & 0xFFFFFF) == 0xFF00FF) continue;
            put_pixel(s, x + xx, y + yy, disabled ? mix(p, T.face, 160) : p);
        }
        return;
    }
    /* the standard images (HINST_COMMCTRL): a small framed square keeps the layout */
    draw_rect(s, x + 2, y + 2, t->bmpw - 4, t->bmph - 4, disabled ? T.gray_text : T.face_dark);
}
static void draw_toolbar(w32win_t *w, canvas_t *s, rect_t r, int f) {
    tb_t *t = TB(w);
    fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    if (!(w->style & 0x40)) hline(s, r.x, r.y, r.w, T.face_light);              /* not CCS_NODIVIDER */
    int cx = r.x + 2, bh = tb_height(w, t);
    for (int i = 0; i < t->n; i++) {
        tbbtn_t *b = &t->b[i]; if (b->state & 8) continue;            /* TBSTATE_HIDDEN */
        int bw = tb_btn_w(w, t, b);
        if (b->style & 1) { vline(s, cx + 3, r.y + 4, bh - 4, T.face_dark); vline(s, cx + 4, r.y + 4, bh - 4, T.face_light); cx += bw; continue; }
        bool en = (b->state & 4) != 0, chk = (b->state & 1) != 0, prs = (b->state & 2) || (t->pressed == i && t->hot == i);
        if (en && (t->hot == i || chk || prs)) {
            if (prs || chk) { fill_rect(s, cx, r.y + 2, bw, bh, chk && !prs ? mix(T.face, WHITE, 128) : T.face); bevel_deep(s, cx, r.y + 2, bw, bh, false); }
            else bevel_deep(s, cx, r.y + 2, bw, bh, true);
        }
        int off = prs || chk ? 1 : 0;
        bool list = w->style & 0x1000;
        int ix = list ? cx + 4 : cx + (bw - t->bmpw) / 2, iy = r.y + 2 + (list || !b->text[0] ? (bh - t->bmph) / 2 : 3);
        tb_draw_image(w, t, b, s, ix + off, iy + off, !en);
        if (b->text[0]) {
            int tx = list ? ix + t->bmpw + 4 : cx + (bw - text_width(f, b->text)) / 2, ty = list ? r.y + 2 + (bh - font_height(f)) / 2 : iy + t->bmph + 2;
            draw_text(s, f, tx + off, ty + off, b->text, en ? T.text : T.gray_text);
        }
        cx += bw;
    }
}
typedef struct { int bmp, id; uint8_t state, style; uint8_t pad[sizeof(void *) == 8 ? 6 : 2]; uintptr_t data; intptr_t str; } TBBUTTON32;
static void tb_add(w32win_t *w, int at, const TBBUTTON32 *src, int n, bool wide) {
    tb_t *t = TB(w);
    if (t->n + n > t->cap) { t->cap = t->n + n + 16; t->b = krealloc(t->b, t->cap * sizeof(tbbtn_t)); }
    if (at < 0 || at > t->n) at = t->n;
    memmove(&t->b[at + n], &t->b[at], (t->n - at) * sizeof(tbbtn_t));
    for (int i = 0; i < n; i++) {
        tbbtn_t *b = &t->b[at + i]; memset(b, 0, sizeof *b);
        b->bmp = src[i].bmp; b->id = src[i].id; b->state = src[i].state; b->style = src[i].style; b->data = src[i].data;
        if (src[i].str >= 0 && src[i].str < 32 && src[i].str < t->nstr && !(src[i].style & 1)) strlcpy(b->text, t->strings[src[i].str], sizeof b->text);
        else if ((uintptr_t)src[i].str >= 0x10000) cc_text_in(w, (const void *)src[i].str, wide, b->text, sizeof b->text);
    }
    t->n += n;
    tb_layout(w);
}
static int tb_find(tb_t *t, int id) { for (int i = 0; i < t->n; i++) if (t->b[i].id == id && !(t->b[i].style & 1)) return i; return -1; }
static bool toolbar_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    tb_t *t = TB(w);
    int i;
    switch (m) {
    case 0x41E: *res = 0; return true;                                             /* TB_BUTTONSTRUCTSIZE */
    case 0x414: case 0x444: tb_add(w, -1, (const TBBUTTON32 *)lp, (int)wp, m == 0x444); draw_control(w); *res = 1; return true;   /* TB_ADDBUTTONS */
    case 0x415: case 0x443: tb_add(w, (int)wp, (const TBBUTTON32 *)lp, 1, m == 0x443); draw_control(w); *res = 1; return true;    /* TB_INSERTBUTTON */
    case 0x416: if ((int)wp >= 0 && (int)wp < t->n) { memmove(&t->b[wp], &t->b[wp + 1], (t->n - wp - 1) * sizeof(tbbtn_t)); t->n--; draw_control(w); *res = 1; } else *res = 0; return true;   /* TB_DELETEBUTTON */
    case 0x418: *res = t->n; return true;                                          /* TB_BUTTONCOUNT */
    case 0x419: *res = tb_find(t, (int)wp); return true;                           /* TB_COMMANDTOINDEX */
    case 0x413: {                                                                  /* TB_ADDBITMAP */
        struct { HINSTANCE inst; uintptr_t id; } *ab = (void *)lp;
        int first = 0; for (int k = 0; k < t->n; k++) first = MAX(first, t->b[k].bmp + 1);
        if (ab && ab->inst && ab->inst != (HINSTANCE)-1) { HGDIOBJ b = ab->inst ? load_bitmap(ab->inst, ab->id, false) : (HGDIOBJ)ab->id; t->bitmap = OBJ(b); }
        else if (ab && !ab->inst) t->bitmap = OBJ((HGDIOBJ)ab->id);
        *res = 0; (void)first; return true; }
    case 0x430: { HANDLE o = t->il; t->il = lp; if (IL(lp)) { t->bmpw = IL(lp)->cx; t->bmph = IL(lp)->cy; } tb_layout(w); draw_control(w); *res = o; return true; }   /* TB_SETIMAGELIST */
    case 0x431: *res = t->il; return true;                                          /* TB_GETIMAGELIST */
    case 0x434: case 0x436: case 0x468: *res = 0; return true;                      /* hot/disabled image lists */
    case 0x41C: case 0x44D: {                                                       /* TB_ADDSTRING: NUL-separated, double NUL */
        int first = t->nstr;
        if (wp && lp < 0x10000) { *res = first; return true; }
        if (m == 0x44D) { const WCHAR *s = (const WCHAR *)lp; while (*s && t->nstr < 32) { int k = 0; while (s[k] && k < 63) { t->strings[t->nstr][k] = s[k] < 256 ? (char)s[k] : '?'; k++; } t->strings[t->nstr][k] = 0; t->nstr++; while (*s) s++; s++; } }
        else { const char *s = (const char *)lp; while (*s && t->nstr < 32) { strlcpy(t->strings[t->nstr++], s, 64); s += strlen(s) + 1; } }
        *res = first; return true; }
    case 0x401: case 0x402: case 0x403: case 0x404: case 0x411: {                  /* enable, check, press, hide, set state */
        i = tb_find(t, (int)wp); if (i < 0) { *res = 0; return true; }
        uint8_t bit = m == 0x401 ? 4 : m == 0x402 ? 1 : m == 0x403 ? 2 : 8;
        if (m == 0x411) t->b[i].state = (uint8_t)LOWORD(lp);
        else if (LOWORD(lp)) t->b[i].state |= bit; else t->b[i].state &= ~bit;
        draw_control(w); *res = 1; return true; }
    case 0x409: case 0x40A: case 0x40B: case 0x40C: case 0x412: {                  /* is enabled / checked / pressed / hidden, get state */
        i = tb_find(t, (int)wp); if (i < 0) { *res = -1; return true; }
        *res = m == 0x412 ? t->b[i].state : (t->b[i].state & (m == 0x409 ? 4 : m == 0x40A ? 1 : m == 0x40B ? 2 : 8)) != 0; return true; }
    case 0x417: {                                                                  /* TB_GETBUTTON */
        if ((int)wp < 0 || (int)wp >= t->n) { *res = 0; return true; }
        TBBUTTON32 *o = (TBBUTTON32 *)lp; memset(o, 0, sizeof *o);
        tbbtn_t *b = &t->b[wp]; o->bmp = b->bmp; o->id = b->id; o->state = b->state; o->style = b->style; o->data = b->data;
        *res = 1; return true; }
    case 0x41D: case 0x433: {                                                      /* TB_GETITEMRECT (index), TB_GETRECT (id) */
        int idx = m == 0x41D ? (int)wp : tb_find(t, (int)wp);
        RECT32 *r = (RECT32 *)lp; if (idx < 0 || idx >= t->n || !r) { *res = 0; return true; }
        int cx = 2; for (int k = 0; k < idx; k++) if (!(t->b[k].state & 8)) cx += tb_btn_w(w, t, &t->b[k]);
        r->l = cx; r->t = 2; r->r = cx + tb_btn_w(w, t, &t->b[idx]); r->b = 2 + tb_height(w, t); *res = 1; return true; }
    case 0x41F: t->btnw = LOWORD(lp); t->btnh = HIWORD(lp); tb_layout(w); *res = 1; return true;   /* TB_SETBUTTONSIZE */
    case 0x420: t->bmpw = LOWORD(lp); t->bmph = HIWORD(lp); tb_layout(w); *res = 1; return true;   /* TB_SETBITMAPSIZE */
    case 0x43A: *res = (tb_btn_w(w, t, &(tbbtn_t){ 0 }) & 0xFFFF) | (tb_height(w, t) << 16); return true;   /* TB_GETBUTTONSIZE */
    case 0x421: tb_layout(w); draw_control(w); *res = 0; return true;              /* TB_AUTOSIZE */
    case 0x454: { DWORD o = t->exstyle; t->exstyle = (DWORD)lp; *res = o; return true; }   /* TB_SETEXTENDEDSTYLE */
    case 0x455: *res = t->exstyle; return true;
    case 0x43C: t->maxtextrows = (int)wp; *res = 1; return true;                    /* TB_SETMAXTEXTROWS */
    case 0x43D: *res = t->maxtextrows; return true;                                  /* TB_GETTEXTROWS */
    case 0x423: *res = (LRESULT)t->tooltips; return true;                            /* TB_GETTOOLTIPS */
    case 0x424: { HANDLE o = t->tooltips; t->tooltips = (HANDLE)lp; *res = (LRESULT)o; return true; }   /* TB_SETTOOLTIPS */
    case 0x427: t->rows = clampi(HIWORD(lp) ? HIWORD(lp) : (int)wp, 1, 8); tb_layout(w); draw_control(w); *res = 1; return true;   /* TB_SETROWS */
    case 0x428: *res = t->rows; return true;                                        /* TB_GETROWS */
    case 0x42A: { int i = tb_find(t, (int)wp); if (i >= 0) t->b[i].id = (int)lp; *res = i >= 0; return true; }   /* TB_SETCMDID */
    case 0x42B: { int i = tb_find(t, (int)wp); if (i >= 0) { t->b[i].bmp = (int)lp; draw_control(w); } *res = i >= 0; return true; }   /* TB_CHANGEBITMAP */
    case 0x42C: { int i = tb_find(t, (int)wp); *res = i >= 0 ? t->b[i].bmp : -1; return true; }   /* TB_GETBITMAP */
    case 0x42F: t->indent = (int)wp; *res = 1; return true;                          /* TB_SETINDENT */
    case 0x438: { DWORD o = w->style; w->style = (DWORD)lp; tb_layout(w); draw_control(w); *res = (LRESULT)o; return true; }   /* TB_SETSTYLE */
    case 0x439: *res = (LRESULT)w->style; return true;                               /* TB_GETSTYLE */
    case 0x445: { LONG *pt = (LONG *)lp; *res = pt ? tb_index_at(w, pt[0], pt[1]) : -1; return true; }   /* TB_HITTEST */
    case 0x453: { int *sz = (int *)lp; if (sz) { int tw = 4; for (int k = 0; k < t->n; k++) if (!(t->b[k].state & 8)) tw += tb_btn_w(w, t, &t->b[k]); sz[0] = tw; sz[1] = tb_height(w, t) + 4; } *res = 1; return true; }   /* TB_GETMAXSIZE */
    case 0x456: *res = t->padding; return true;
    case 0x457: t->padding = (int)lp; draw_control(w); *res = 0; return true;
    case 0x44A: case 0x45F: *res = 1; return true;
    case 0x42D: case 0x44B: { int idx = tb_find(t, (int)wp); *res = idx >= 0 && t->b[idx].text[0] ? (LRESULT)strlen(t->b[idx].text) : -1; if (idx >= 0 && lp) cc_text_out(t->b[idx].text, (void *)lp, 64, m == 0x44B); return true; }   /* TB_GETBUTTONTEXT */
    case 0x43F: case 0x441: {                                                      /* TB_GETBUTTONINFO */
        int idx = tb_find(t, (int)wp); uint8_t *bi = (uint8_t *)lp; if (idx < 0 || !bi) { *res = -1; return true; }
        DWORD mask = *(DWORD *)(bi + 4);
        if (mask & 8) *(int *)(bi + 8) = t->b[idx].id; if (mask & 1) *(int *)(bi + 12) = t->b[idx].bmp; if (mask & 4) bi[16] = t->b[idx].state; if (mask & 8 && 0) {}
        *res = idx; return true; }
    case 0x440: case 0x442: {                                                      /* TB_SETBUTTONINFO */
        int idx = tb_find(t, (int)wp); const uint8_t *bi = (const uint8_t *)lp; if (idx < 0 || !bi) { *res = 0; return true; }
        DWORD mask = *(const DWORD *)(bi + 4);
        if (mask & 1) t->b[idx].bmp = *(const int *)(bi + 12);
        if (mask & 4) t->b[idx].state = bi[16];
        if (mask & 2) { const void *s = *(void *const *)(bi + 24 + sizeof(void *)); cc_text_in(w, s, m == 0x440 ? false : true, t->b[idx].text, 64); }
        draw_control(w); *res = 1; return true; }
    case WM_SIZE: tb_layout(w); draw_control(w); *res = 0; return true;
    }
    return false;
}
static bool toolbar_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    tb_t *t = TB(w);
    int i = tb_index_at(w, lx, ly);
    if (type == ME_LEAVE) i = -1;
    if (i != t->hot) { t->hot = i; draw_control(w); }
    if (type == ME_DOWN && (btn & MB_LEFT) && i >= 0 && (t->b[i].state & 4) && !(t->b[i].style & 1)) { t->pressed = i; draw_control(w); }
    if (type == ME_UP && t->pressed >= 0) {
        int p = t->pressed; t->pressed = -1; draw_control(w);
        if (p == i && i >= 0) {
            tbbtn_t *b = &t->b[i];
            if (b->style & 2) { if (b->style & 4) { for (int k = 0; k < t->n; k++) if (t->b[k].style & 4) t->b[k].state &= ~1; b->state |= 1; } else b->state ^= 1; draw_control(w); }   /* TBSTYLE_CHECK, GROUP */
            if (w->parent) w32_post(w->proc, (uintptr_t)w->parent, WM_COMMAND, b->id & 0xFFFF, (uintptr_t)w);
        }
    }
    return true;
}

/* ================================================================ status bar */
typedef struct { int nparts; int right[32]; char text[32][128]; char tip[32][128]; HANDLE icon[32]; bool simple; char simple_text[128]; } sb_t;
static sb_t *SB(w32win_t *w) { if (!w->cc) { sb_t *s = kzalloc(sizeof *s); s->nparts = 1; s->right[0] = -1; w->cc = s; } return w->cc; }
static void sb_layout(w32win_t *w) {
    if (!w->parent || (w->style & 4)) return;                   /* CCS_NORESIZE */
    int h = font_height(ctl_font(w)) + 8;
    w->x = 0; w->w = w->parent->w; w->h = h; w->y = (w->style & 3) == 1 ? 0 : w->parent->h - h;
}
static void draw_status(w32win_t *w, canvas_t *s, rect_t r, int f) {
    sb_t *b = SB(w);
    fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    hline(s, r.x, r.y, r.w, T.face_dark);
    int left = 0, n = b->simple ? 1 : b->nparts;
    for (int i = 0; i < n; i++) {
        int right = b->simple || b->right[i] < 0 ? r.w - (w->style & 0x100 ? 18 : 2) : MIN(b->right[i], r.w);
        if (right <= left) continue;
        const char *t = b->simple ? b->simple_text : b->text[i];
        rect_t pr = R(r.x + left + 1, r.y + 2, right - left - 2, r.h - 4);
        if (i < n - 1 || !b->simple) { hline(s, pr.x, pr.y, pr.w, T.face_dark); vline(s, pr.x, pr.y, pr.h, T.face_dark); hline(s, pr.x, pr.y + pr.h - 1, pr.w, T.face_light); vline(s, pr.x + pr.w - 1, pr.y, pr.h, T.face_light); }
        rect_t o = canvas_push_clip(s, R(pr.x + 2, pr.y, pr.w - 4, pr.h));
        int tw = text_width(f, t), tx = pr.x + 4;
        const char *tab = strchr(t, '\t');
        if (tab) { tx = tab[1] == '\t' ? pr.x + pr.w - 4 - text_width(f, tab + 2) : pr.x + (pr.w - text_width(f, tab + 1)) / 2; t = tab[1] == '\t' ? tab + 2 : tab + 1; }
        (void)tw;
        draw_text(s, f, tx, pr.y + (pr.h - font_height(f)) / 2, t, T.text);
        s->clip = o;
        left = right;
    }
    if (w->style & 0x100) for (int k = 0; k < 3; k++) for (int j = 0; j <= k; j++) { put_pixel(s, r.x + r.w - 4 - k * 4 + j * 4, r.y + r.h - 4 - j * 4, T.face_dark); }   /* SBARS_SIZEGRIP */
}
static bool status_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    sb_t *b = SB(w);
    switch (m) {
    case 0x404: { int n = MIN((int)wp, 32); const int *e = (const int *)lp; b->nparts = MAX(1, n); for (int i = 0; i < n; i++) b->right[i] = e[i]; draw_control(w); *res = 1; return true; }   /* SB_SETPARTS */
    case 0x406: { int n = (int)wp; int *e = (int *)lp; for (int i = 0; e && i < MIN(n, b->nparts); i++) e[i] = b->right[i]; *res = b->nparts; return true; }   /* SB_GETPARTS */
    case 0x401: case 0x40B: {                                                       /* SB_SETTEXT */
        int part = wp & 0xFF; char *dst = part == 255 ? b->simple_text : part < 32 ? b->text[part] : NULL;
        if (dst) cc_text_in(w, (const void *)lp, m == 0x40B, dst, 128);
        if (part == 0 && b->simple) cc_text_in(w, (const void *)lp, m == 0x40B, b->simple_text, 128);
        draw_control(w); *res = 1; return true; }
    case 0x402: case 0x40D: { int part = wp & 0xFF; const char *t = part < 32 ? b->text[part] : ""; cc_text_out(t, (void *)lp, 128, m == 0x40D); *res = strlen(t); return true; }   /* SB_GETTEXT */
    case 0x403: case 0x40C: { int part = wp & 0xFF; *res = part < 32 ? strlen(b->text[part]) : 0; return true; }   /* SB_GETTEXTLENGTH */
    case 0x409: b->simple = wp != 0; draw_control(w); *res = 0; return true;      /* SB_SIMPLE */
    case 0x40E: *res = b->simple; return true;                                     /* SB_ISSIMPLE */
    case 0x40A: { int part = (int)wp; RECT32 *r = (RECT32 *)lp; if (!r || part >= b->nparts) { *res = 0; return true; } r->l = part ? b->right[part - 1] : 0; r->r = b->right[part] < 0 ? w->w : b->right[part]; r->t = 2; r->b = w->h - 2; *res = 1; return true; }   /* SB_GETRECT */
    case 0x407: { int *v = (int *)lp; if (v) { v[0] = 0; v[1] = 2; v[2] = 2; } *res = 1; return true; }   /* SB_GETBORDERS */
    case 0x408: *res = 0; return true;                                              /* SB_SETMINHEIGHT */
    case 0x40F: { int part = (int)wp & 0xFF; if (part >= 0 && part < 32) { HANDLE o = b->icon[part]; b->icon[part] = (HANDLE)lp; draw_control(w); *res = (LRESULT)o; } else *res = 0; return true; }   /* SB_SETICON */
    case 0x414: { int part = (int)wp & 0xFF; *res = part < 32 ? (LRESULT)b->icon[part] : 0; return true; }   /* SB_GETICON */
    case 0x410: case 0x411: { int part = (int)wp & 0xFF; if (part >= 0 && part < 32) cc_text_in(w, (const void *)lp, m == 0x411, b->tip[part], 128); *res = 1; return true; }   /* SETTIPTEXT */
    case 0x412: case 0x413: { int part = (int)wp & 0xFF; const char *tp = part < 32 ? b->tip[part] : ""; cc_text_out(tp, (void *)lp, 128, m == 0x413); *res = strlen(tp); return true; }   /* GETTIPTEXT */
    case 0x2001: *res = 1; return true;                                             /* SB_SETBKCOLOR */
    case WM_SIZE: sb_layout(w); draw_control(w); *res = 0; return true;
    case WM_SETTEXT: cc_text_in(w, (const void *)lp, w->unicode, b->text[0], 128); draw_control(w); *res = 1; return true;
    }
    return false;
}

/* ================================================================ rebar: bands of child windows side by side */
typedef struct { uintptr_t child; int minw, minh, cx, id; char text[32]; } band_t;
typedef struct { band_t band[16]; int n; } rb_t;
static rb_t *RB(w32win_t *w) { if (!w->cc) w->cc = kzalloc(sizeof(rb_t)); return w->cc; }
static void rb_layout(w32win_t *w) {
    rb_t *r = RB(w);
    int h = 4;
    for (int i = 0; i < r->n; i++) h = MAX(h, r->band[i].minh + 4);
    if (w->parent && !(w->style & 4)) { w->x = 0; w->y = 0; w->w = w->parent->w; w->h = h; }
    int x = 2, f = ctl_font(w);
    for (int i = 0; i < r->n; i++) {
        band_t *b = &r->band[i]; w32win_t *c = W(b->child);
        if (b->text[0]) x += text_width(f, b->text) + 8;
        int bw = i == r->n - 1 ? w->w - x - 2 : MAX(b->cx, b->minw);
        if (c) { c->x = x; c->y = 2; c->w = MAX(bw, 1); c->h = MAX(b->minh, 1); c->visible = true; }
        x += MAX(bw, 0) + 6;
    }
}
static void draw_rebar(w32win_t *w, canvas_t *s, rect_t r, int f) {
    rb_t *b = RB(w);
    fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    hline(s, r.x, r.y + r.h - 2, r.w, T.face_dark); hline(s, r.x, r.y + r.h - 1, r.w, T.face_light);
    int x = r.x + 2;
    for (int i = 0; i < b->n; i++) if (b->band[i].text[0]) { draw_text(s, f, x, r.y + (r.h - font_height(f)) / 2, b->band[i].text, T.text); x += text_width(f, b->band[i].text) + 8; }
}
static bool rebar_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    rb_t *r = RB(w);
    switch (m) {
    case 0x401: case 0x40A: case 0x406: case 0x40B: {                              /* RB_INSERTBAND, RB_SETBANDINFO */
        const uint8_t *bi = (const uint8_t *)lp; if (!bi) { *res = 0; return true; }
        bool insert = m == 0x401 || m == 0x40A, wide = m == 0x40A || m == 0x40B;
        int idx = insert ? ((int)wp < 0 || (int)wp > r->n ? r->n : (int)wp) : (int)wp;
        if (insert) { if (r->n >= 16) { *res = 0; return true; } memmove(&r->band[idx + 1], &r->band[idx], (r->n - idx) * sizeof(band_t)); memset(&r->band[idx], 0, sizeof(band_t)); r->n++; }
        else if (idx < 0 || idx >= r->n) { *res = 0; return true; }
        band_t *b = &r->band[idx];
        DWORD mask = *(const DWORD *)(bi + 4); size_t P8 = sizeof(void *);
        /* REBARBANDINFO: cbSize, fMask, fStyle, clrFore, clrBack, lpText, cch, iImage, hwndChild, cxMinChild, cyMinChild, cx, hbmBack, wID */
        size_t o_text = 20, o_cch = 20 + P8, o_child = o_cch + 8, o_minw = o_child + P8, o_cx = o_minw + 8, o_bmp = o_cx + 4, o_id = o_bmp + P8;
        o_text = (o_text + P8 - 1) & ~(P8 - 1);
        if (mask & 4) cc_text_in(w, *(void *const *)(bi + o_text), wide, b->text, 32);
        if (mask & 0x10) { b->child = *(const uintptr_t *)(bi + ((o_child + P8 - 1) & ~(P8 - 1))); w32win_t *c = W(b->child); if (c && c->parent != w) { /* reparent */ } }
        if (mask & 0x20) { b->minw = *(const int *)(bi + o_minw + (P8 == 8 ? 4 : 0)); b->minh = *(const int *)(bi + o_minw + 4 + (P8 == 8 ? 4 : 0)); }
        if (mask & 0x40) b->cx = *(const int *)(bi + o_cx + (P8 == 8 ? 4 : 0));
        if (mask & 0x100) b->id = *(const int *)(bi + o_id + (P8 == 8 ? 4 : 0));
        rb_layout(w); draw_control(w); *res = 1; return true; }
    case 0x402: if ((int)wp < r->n) { memmove(&r->band[wp], &r->band[wp + 1], (r->n - wp - 1) * sizeof(band_t)); r->n--; rb_layout(w); } *res = 1; return true;   /* RB_DELETEBAND */
    case 0x40C: *res = r->n; return true;                                           /* RB_GETBANDCOUNT */
    case 0x40D: *res = 1; return true;                                              /* RB_GETROWCOUNT */
    case 0x41B: *res = w->h; return true;                                           /* RB_GETBARHEIGHT */
    case 0x40E: *res = w->h; return true;                                           /* RB_GETROWHEIGHT */
    case 0x404: case 0x423: case 0x41C: case 0x41E: case 0x426: *res = 1; return true;   /* bar info, show band, maximize, minimize, ... */
    case WM_SIZE: rb_layout(w); draw_control(w); *res = 0; return true;
    }
    return false;
}

/* ================================================================ progress bar, trackbar, up-down */
typedef struct { int lo, hi, pos, step, page, line; uint32_t bar; uintptr_t buddy; bool drag; bool marquee; int state; uint32_t bk; int ticks[64], ntick, ticfreq, thumblen, sel_start, sel_end; bool has_sel; uintptr_t tip; int base; uint32_t accel[4]; int naccel; } rng_t;
static rng_t *RNG(w32win_t *w) { if (!w->cc) { rng_t *r = kzalloc(sizeof *r); r->hi = 100; r->step = 10; r->page = 10; r->line = 1; r->thumblen = 20; r->base = 10; r->sel_start = r->sel_end = 0; w->cc = r; } return w->cc; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static void cc_draw_progress(w32win_t *w, canvas_t *s, rect_t r) {
    rng_t *g = RNG(w);
    draw_sunken_box(s, r, g->bk ? g->bk : T.window_bg);
    int span = g->hi - g->lo; if (span <= 0) return;
    bool vert = w->style & 4;
    int len = vert ? r.h - 4 : r.w - 4, fill = (int)((int64_t)(clampi(g->pos, g->lo, g->hi) - g->lo) * len / span);
    uint32_t c = g->bar ? g->bar : (g->state == 2 ? RGB(200, 40, 40) : g->state == 1 ? RGB(215, 170, 30) : RGB(6, 176, 37));
    if (g->marquee) {
        int chunk = MAX(24, len / 4), off = (int)((timer_ticks() * 3) % (uint32_t)(len + chunk)) - chunk;
        rect_t old = canvas_push_clip(s, R(r.x + 2, r.y + 2, len, vert ? r.h - 4 : r.h - 4));
        if (vert) fill_rect(s, r.x + 2, r.y + r.h - 2 - off, r.w - 4, chunk, c); else fill_rect(s, r.x + 2 + off, r.y + 2, chunk, r.h - 4, c);
        s->clip = old;
        return;
    }
    if (w->style & 1) { if (vert) fill_rect(s, r.x + 2, r.y + r.h - 2 - fill, r.w - 4, fill, c); else fill_rect(s, r.x + 2, r.y + 2, fill, r.h - 4, c); return; }   /* PBS_SMOOTH */
    int chunk = MAX(6, (vert ? r.w : r.h) * 2 / 3);
    for (int x = 0; x + chunk - 2 <= fill + chunk - 2 && x < fill; x += chunk) {
        int seg = MIN(chunk - 2, len - x);
        if (vert) fill_rect(s, r.x + 2, r.y + r.h - 2 - x - seg, r.w - 4, seg, c); else fill_rect(s, r.x + 2 + x, r.y + 2, seg, r.h - 4, c);
    }
}
static bool progress_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    rng_t *g = RNG(w); int old = g->pos;
    switch (m) {
    case 0x401: *res = (g->lo & 0xFFFF) | (g->hi << 16); g->lo = LOWORD(lp); g->hi = HIWORD(lp); break;   /* PBM_SETRANGE */
    case 0x406: *res = (g->lo & 0xFFFF) | (g->hi << 16); g->lo = (int)wp; g->hi = (int)lp; break;           /* PBM_SETRANGE32 */
    case 0x402: g->pos = (int)wp; *res = old; break;                                                         /* PBM_SETPOS */
    case 0x403: g->pos += (int)wp; *res = old; break;                                                        /* PBM_DELTAPOS */
    case 0x404: *res = g->step; g->step = (int)wp; return true;                                              /* PBM_SETSTEP */
    case 0x405: g->pos += g->step; if (g->pos > g->hi) g->pos = g->lo + (g->pos - g->hi); *res = old; break;   /* PBM_STEPIT */
    case 0x407: { int *r = (int *)lp; if (r) { r[0] = g->lo; r[1] = g->hi; } *res = wp ? g->lo : g->hi; return true; }   /* PBM_GETRANGE */
    case 0x408: *res = g->pos; return true;                                                                  /* PBM_GETPOS */
    case 0x409: *res = 0; g->bar = cref((COLORREF)lp); break;                                                /* PBM_SETBARCOLOR */
    case 0x2001: *res = 0; g->bk = cref((COLORREF)lp); break;                                                /* PBM_SETBKCOLOR */
    case 0x40A: g->marquee = wp != 0; draw_control(w); *res = 0; return true;                                /* PBM_SETMARQUEE */
    case 0x40D: *res = g->step; return true;                                                                 /* PBM_GETSTEP */
    case 0x40E: *res = (LRESULT)colref(g->bk); return true;
    case 0x40F: *res = (LRESULT)colref(g->bar); return true;
    case 0x410: g->state = (int)wp; draw_control(w); *res = 0; return true;                                  /* PBM_SETSTATE */
    case 0x411: *res = g->state; return true;                                                                /* PBM_GETSTATE */
    default: return false;
    }
    g->pos = clampi(g->pos, MIN(g->lo, g->hi), MAX(g->lo, g->hi));
    draw_control(w);
    return true;
}
static void trackbar_geom(w32win_t *w, rng_t *g, rect_t *chan, rect_t *thumb) {
    rect_t r = R(0, 0, w->w, w->h); bool vert = (w->style & 2) != 0; int span = MAX(1, g->hi - g->lo);
    int tl = CLAMP(g->thumblen, 8, 60);
    if (!vert) {
        *chan = R(8, r.h / 2 - 2, MAX(1, r.w - 16), 4);
        int tx = 8 + (int)((int64_t)(clampi(g->pos, g->lo, g->hi) - g->lo) * (r.w - 16) / span);
        *thumb = R(tx - 5, r.h / 2 - tl / 2, 11, tl);
    } else {
        *chan = R(r.w / 2 - 2, 8, 4, MAX(1, r.h - 16));
        int ty = 8 + (int)((int64_t)(clampi(g->pos, g->lo, g->hi) - g->lo) * (r.h - 16) / span);
        *thumb = R(r.w / 2 - tl / 2, ty - 5, tl, 11);
    }
}
static void draw_trackbar(w32win_t *w, canvas_t *s, rect_t r) {
    rng_t *g = RNG(w);
    fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    bool vert = w->style & 2;
    int span = MAX(1, g->hi - g->lo);
    int tl = CLAMP(g->thumblen, 8, 60);
    int chan_x = r.x + 8, chan_y = vert ? r.y + 8 : r.y + r.h / 2 - 2, chan_w = vert ? 4 : r.w - 16, chan_h = vert ? r.h - 16 : 4;
    bevel_deep(s, chan_x, chan_y, chan_w, chan_h, false);
    if (g->has_sel && g->sel_start != g->sel_end) {
        int a = clampi(g->sel_start, g->lo, g->hi), b = clampi(g->sel_end, g->lo, g->hi); if (a > b) { int q = a; a = b; b = q; }
        if (!vert) { int x0 = chan_x + (int)((int64_t)(a - g->lo) * chan_w / span), x1 = chan_x + (int)((int64_t)(b - g->lo) * chan_w / span); fill_rect(s, x0, chan_y + 1, MAX(1, x1 - x0), 2, T.select); }
        else { int y0 = chan_y + (int)((int64_t)(a - g->lo) * chan_h / span), y1 = chan_y + (int)((int64_t)(b - g->lo) * chan_h / span); fill_rect(s, chan_x + 1, y0, 2, MAX(1, y1 - y0), T.select); }
    }
    int tx = vert ? r.x + r.w / 2 - tl / 2 : r.x + 8 + (int)((int64_t)(clampi(g->pos, g->lo, g->hi) - g->lo) * (r.w - 16) / span) - 5;
    int ty = vert ? r.y + 8 + (int)((int64_t)(clampi(g->pos, g->lo, g->hi) - g->lo) * (r.h - 16) / span) - 5 : r.y + r.h / 2 - tl / 2;
    int tw = vert ? tl : 11, th = vert ? 11 : tl;
    fill_rect(s, tx, ty, tw, th, T.face); bevel_deep(s, tx, ty, tw, th, true);
    if (!(w->style & 0x10)) {
        if (g->ntick > 0) {
            for (int i = 0; i < g->ntick; i++) { int v = clampi(g->ticks[i], g->lo, g->hi); int p = vert ? r.y + 8 + (int)((int64_t)(v - g->lo) * (r.h - 16) / span) : r.x + 8 + (int)((int64_t)(v - g->lo) * (r.w - 16) / span); if (vert) hline(s, r.x + r.w / 2 + 10, p, 4, T.text); else vline(s, p, r.y + r.h - 5, 3, T.text); }
        } else if (g->ticfreq > 0) {
            for (int v = g->lo; v <= g->hi; v += g->ticfreq) { int p = vert ? r.y + 8 + (int)((int64_t)(v - g->lo) * (r.h - 16) / span) : r.x + 8 + (int)((int64_t)(v - g->lo) * (r.w - 16) / span); if (vert) hline(s, r.x + r.w / 2 + 10, p, 4, T.text); else vline(s, p, r.y + r.h - 5, 3, T.text); }
        } else if (!vert) for (int k = 0; k <= MIN(span, 20); k++) vline(s, r.x + 8 + k * (r.w - 16) / MIN(span, 20), r.y + r.h - 5, 3, T.text);
    }
}
static void track_notify(w32win_t *w, int code) {
    rng_t *g = RNG(w);
    if (w->parent) w32_post(w->proc, (uintptr_t)w->parent, (w->style & 2) ? 0x115 : 0x114, code | (g->pos << 16), (uintptr_t)w);   /* WM_VSCROLL / WM_HSCROLL */
}
static bool trackbar_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    rng_t *g = RNG(w);
    switch (m) {
    case 0x400: *res = g->pos; return true;                                          /* TBM_GETPOS */
    case 0x401: *res = g->lo; return true; case 0x402: *res = g->hi; return true;    /* TBM_GETRANGEMIN/MAX */
    case 0x405: g->pos = clampi((int)lp, g->lo, g->hi); break;                       /* TBM_SETPOS */
    case 0x406: g->lo = LOWORD(lp); g->hi = HIWORD(lp); break;                       /* TBM_SETRANGE */
    case 0x407: g->lo = (int)lp; break; case 0x408: g->hi = (int)lp; break;           /* TBM_SETRANGEMIN/MAX */
    case 0x415: { int o = g->page; g->page = (int)lp; *res = o; return true; }        /* TBM_SETPAGESIZE */
    case 0x417: { int o = g->line; g->line = (int)lp; *res = o; return true; }        /* TBM_SETLINESIZE */
    case 0x416: *res = g->page; return true; case 0x418: *res = g->line; return true;
    case 0x403: { int i = (int)wp; *res = i >= 0 && i < g->ntick ? g->ticks[i] : -1; return true; }   /* TBM_GETTIC */
    case 0x404: { int v = (int)lp; if (g->ntick < 64 && v >= g->lo && v <= g->hi) { int pos = 0; while (pos < g->ntick && g->ticks[pos] < v) pos++; if (pos == g->ntick || g->ticks[pos] != v) { memmove(&g->ticks[pos + 1], &g->ticks[pos], (g->ntick - pos) * sizeof(int)); g->ticks[pos] = v; g->ntick++; } } draw_control(w); *res = 1; return true; }   /* TBM_SETTIC */
    case 0x409: g->ntick = 0; draw_control(w); *res = 0; return true;               /* TBM_CLEARTICS */
    case 0x40A: g->sel_start = LOWORD(lp); g->sel_end = HIWORD(lp); g->has_sel = true; draw_control(w); *res = 0; return true;   /* TBM_SETSEL */
    case 0x40B: g->sel_start = (int)lp; g->has_sel = true; draw_control(w); *res = 0; return true;
    case 0x40C: g->sel_end = (int)lp; g->has_sel = true; draw_control(w); *res = 0; return true;
    case 0x40E: *res = (LRESULT)(g->ntick ? &g->ticks[0] : NULL); return true;      /* TBM_GETPTICS */
    case 0x40F: { int i = (int)wp; if (i < 0 || i >= g->ntick) { *res = -1; return true; } int len = (w->style & 2 ? w->h : w->w) - 16; *res = 8 + (int)((int64_t)(g->ticks[i] - g->lo) * MAX(0, len) / MAX(1, g->hi - g->lo)); return true; }   /* TBM_GETTICPOS */
    case 0x410: *res = g->ntick; return true;                                       /* TBM_GETNUMTICS */
    case 0x411: *res = g->has_sel ? g->sel_start : 0; return true;
    case 0x412: *res = g->has_sel ? g->sel_end : 0; return true;
    case 0x413: g->has_sel = false; draw_control(w); *res = 0; return true;         /* TBM_CLEARSEL */
    case 0x414: if ((int)wp > 0) { g->ticfreq = (int)wp; draw_control(w); } *res = 0; return true;   /* TBM_SETTICFREQ */
    case 0x419: case 0x41A: { RECT32 *out = (RECT32 *)lp; rect_t ch, th; trackbar_geom(w, g, &ch, &th); rect_t q = m == 0x419 ? th : ch; if (out) { out->l = q.x; out->t = q.y; out->r = q.x + q.w; out->b = q.y + q.h; } *res = 1; return true; }   /* thumb/channel rect */
    case 0x41B: g->thumblen = clampi((int)lp, 8, 60); draw_control(w); *res = 0; return true;
    case 0x41C: *res = g->thumblen; return true;
    case 0x41D: g->tip = (uintptr_t)lp; *res = 0; return true;
    case 0x41E: *res = (LRESULT)g->tip; return true;
    case 0x420: case 0x421: *res = 0; return true;
    case 0x422: g->pos = clampi((int)lp, g->lo, g->hi); track_notify(w, 4); draw_control(w); *res = 0; return true;
    default: return false;
    }
    g->pos = clampi(g->pos, g->lo, g->hi); draw_control(w); *res = 0;
    return true;
}
static bool trackbar_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    rng_t *g = RNG(w);
    bool vert = w->style & 2;
    if (type == ME_DOWN && (btn & MB_LEFT)) g->drag = true;
    if ((type == ME_DOWN || type == ME_MOVE) && g->drag) {
        int len = (vert ? w->h : w->w) - 16, v = (vert ? ly : lx) - 8;
        int pos = g->lo + (int)((int64_t)clampi(v, 0, len) * (g->hi - g->lo) / MAX(len, 1));
        if (pos != g->pos) { g->pos = pos; draw_control(w); track_notify(w, 5); }   /* TB_THUMBTRACK */
    }
    if (type == ME_UP && g->drag) { g->drag = false; track_notify(w, 4); track_notify(w, 8); }   /* TB_THUMBPOSITION, TB_ENDTRACK */
    if (type == ME_WHEEL) { g->pos = clampi(g->pos + (btn > 0 ? -g->line : g->line), g->lo, g->hi); draw_control(w); track_notify(w, btn > 0 ? 0 : 1); }
    return true;
}
static void draw_updown(w32win_t *w, canvas_t *s, rect_t r) {
    bool horz = w->style & 0x40;
    if (horz) { draw_scrollbar(s, r, 1, 1, 0, false); return; }
    int h = r.h / 2;
    fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    bevel_deep(s, r.x, r.y, r.w, h, true); bevel_deep(s, r.x, r.y + h, r.w, r.h - h, true);
    int cx = r.x + r.w / 2;
    for (int i = 0; i < 3; i++) { hline(s, cx - i, r.y + h / 2 - 1 + i, 2 * i + 1, T.text); hline(s, cx - i, r.y + h + (r.h - h) / 2 + 1 - i, 2 * i + 1, T.text); }
}
static void updown_buddy(w32win_t *w) {
    rng_t *g = RNG(w); w32win_t *b = W(g->buddy);
    if (b && (w->style & 2)) { char t[24]; if (g->base == 16) snprintf(t, sizeof t, "%X", g->pos); else snprintf(t, sizeof t, "%d", g->pos); strlcpy(b->text, t, sizeof b->text); draw_control(b); }   /* UDS_SETBUDDYINT */
}
static bool updown_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    rng_t *g = RNG(w);
    switch (m) {
    case 0x465: g->lo = (int16_t)HIWORD(lp); g->hi = (int16_t)LOWORD(lp); *res = 0; return true;   /* UDM_SETRANGE (max, min) */
    case 0x46F: g->lo = (int)wp; g->hi = (int)lp; *res = 0; return true;                         /* UDM_SETRANGE32 */
    case 0x466: *res = (g->hi & 0xFFFF) | (g->lo << 16); return true;                             /* UDM_GETRANGE */
    case 0x470: if (wp) *(int *)wp = g->lo; if (lp) *(int *)lp = g->hi; *res = 0; return true;     /* UDM_GETRANGE32 */
    case 0x467: case 0x471: { int o = g->pos; g->pos = clampi((int)(m == 0x467 ? (int16_t)LOWORD(lp) : lp), MIN(g->lo, g->hi), MAX(g->lo, g->hi)); updown_buddy(w); *res = o; return true; }   /* UDM_SETPOS(32) */
    case 0x468: case 0x472: {                                                                     /* UDM_GETPOS(32): from the buddy's text */
        w32win_t *b = W(g->buddy); if (b && (w->style & 2) && b->text[0]) { if (g->base == 16) { int v = 0; for (const char *q = b->text; *q; q++) { int dgt = *q >= '0' && *q <= '9' ? *q - '0' : *q >= 'a' && *q <= 'f' ? *q - 'a' + 10 : *q >= 'A' && *q <= 'F' ? *q - 'A' + 10 : -1; if (dgt < 0) break; v = v * 16 + dgt; } g->pos = v; } else g->pos = atoi(b->text); }
        *res = m == 0x468 ? (g->pos & 0xFFFF) : g->pos; if (m == 0x472 && wp) *(BOOL *)wp = 0; return true; }
    case 0x469: { uintptr_t o = g->buddy; g->buddy = wp; w32win_t *b = W(wp);
        if (b && (w->style & 0x14) && w->parent == b->parent) { w->h = b->h; w->y = b->y; if (w->style & 4) { w->x = b->x + b->w; } else { w->x = b->x - w->w; } }   /* UDS_ALIGNRIGHT/LEFT */
        updown_buddy(w); *res = o; return true; }
    case 0x46A: *res = g->buddy; return true;                                                     /* UDM_GETBUDDY */
    case 0x46B: { const uint32_t *a = (const uint32_t *)lp; if (a) { g->accel[0] = a[0]; g->accel[1] = a[1]; g->naccel = 1; } *res = 1; return true; }   /* UDM_SETACCEL */
    case 0x46C: { uint32_t *a = (uint32_t *)lp; if (a) for (int i = 0; i < g->naccel; i++) { a[2 * i] = g->accel[2 * i]; a[2 * i + 1] = g->accel[2 * i + 1]; } *res = g->naccel; return true; }   /* UDM_GETACCEL */
    case 0x46D: { int o = g->base; if (wp == 10 || wp == 16) g->base = (int)wp; updown_buddy(w); *res = o; return true; }   /* UDM_SETBASE */
    case 0x46E: *res = g->base; return true;                                                       /* UDM_GETBASE */
    }
    return false;
}
static bool updown_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    if (type != ME_DOWN || !(btn & MB_LEFT)) return true;
    rng_t *g = RNG(w);
    bool up = (w->style & 0x40) ? lx >= w->w / 2 : ly < w->h / 2;
    int step = g->hi >= g->lo ? 1 : -1;
    int np = g->pos + (up ? step : -step);
    if (np < MIN(g->lo, g->hi) || np > MAX(g->lo, g->hi)) { if (w->style & 1) np = up ? g->lo : g->hi; else return true; }   /* UDS_WRAP */
    struct { NMHDR32 h; int pos, delta; } nm = { { 0 }, g->pos, up ? step : -step };
    if (notify_parent_sz(w, -722, &nm.h, sizeof nm)) return true;                                               /* UDN_DELTAPOS: non-zero cancels */
    g->pos = np; updown_buddy(w);
    if (w->parent) w32_post(w->proc, (uintptr_t)w->parent, (w->style & 0x40) ? 0x114 : 0x115, 4 | (g->pos << 16), (uintptr_t)w);
    return true;
}

/* ================================================================ tab control */
typedef struct { char text[64]; LPARAM data; int image; } tabitem_t;
typedef struct { tabitem_t it[64]; int n, sel; HANDLE il; } tab_t;
static tab_t *TABC(w32win_t *w) { if (!w->cc) { tab_t *t = kzalloc(sizeof *t); t->sel = -1; w->cc = t; } return w->cc; }
static int tab_h(w32win_t *w) { return font_height(ctl_font(w)) + 8; }
static int tab_x(w32win_t *w, int i) { tab_t *t = TABC(w); int x = 2, f = ctl_font(w); for (int k = 0; k < i && k < t->n; k++) x += text_width(f, t->it[k].text) + 16; return x; }
static void draw_tabs(w32win_t *w, canvas_t *s, rect_t r, int f) {
    tab_t *t = TABC(w); int th = tab_h(w);
    fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    bevel_deep(s, r.x, r.y + th, r.w, r.h - th, true);
    for (int i = 0; i < t->n; i++) {
        int x = r.x + tab_x(w, i), tw = text_width(f, t->it[i].text) + 16;
        bool sel = i == t->sel;
        int y = r.y + (sel ? 0 : 2), h = th - (sel ? 0 : 2) + (sel ? 1 : 0);
        fill_rect(s, x, y, tw, h, sel ? T.face : mix(T.face, T.face_dark, 40));
        hline(s, x + 1, y, tw - 2, T.face_light); vline(s, x, y + 1, h - 1, T.face_light); vline(s, x + tw - 1, y + 1, h - 1, T.face_dark);
        int tx = x + 8; imglist_t *il = IL(t->il);
        if (il && t->it[i].image >= 0 && t->it[i].image < il->n) { for (int yy = 0; yy < il->cy && yy < h - 4; yy++) for (int xx = 0; xx < il->cx && tx + xx < x + tw - 4; xx++) { uint32_t px = il->strip->px[(size_t)yy * il->strip->stride + t->it[i].image * il->cx + xx]; if (px >> 24) put_pixel(s, tx + xx, y + (h - il->cy) / 2 + yy, px); } tx += il->cx + 4; }
        draw_text(s, f, tx, y + (th - font_height(f)) / 2, t->it[i].text, T.text);
    }
}
/* TCITEM: mask, dwState, dwStateMask, pszText, cchTextMax, iImage, lParam */
static void tab_set(w32win_t *w, tabitem_t *it, const uint8_t *ti, bool wide) {
    DWORD mask = *(const DWORD *)ti; size_t P8 = sizeof(void *);
    size_t o_text = (12 + P8 - 1) & ~(P8 - 1), o_img = o_text + P8 + 4, o_lp = (o_img + 4 + P8 - 1) & ~(P8 - 1);
    if (mask & 1) cc_text_in(w, *(void *const *)(ti + o_text), wide, it->text, sizeof it->text);
    if (mask & 2) it->image = *(const int *)(ti + o_img);
    if (mask & 8) it->data = *(const LPARAM *)(ti + o_lp);
}
static bool tab_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    tab_t *t = TABC(w);
    switch (m) {
    case 0x1307: case 0x133E: {                                                     /* TCM_INSERTITEM */
        if (t->n >= 64) { *res = -1; return true; }
        int i = clampi((int)wp, 0, t->n); memmove(&t->it[i + 1], &t->it[i], (t->n - i) * sizeof(tabitem_t)); memset(&t->it[i], 0, sizeof(tabitem_t)); t->n++;
        tab_set(w, &t->it[i], (const uint8_t *)lp, m == 0x133E);
        if (t->sel < 0) t->sel = 0; else if (i <= t->sel && t->n > 1) t->sel++;
        draw_control(w); *res = i; return true; }
    case 0x1306: case 0x133D: if ((int)wp < t->n) { tab_set(w, &t->it[wp], (const uint8_t *)lp, m == 0x133D); draw_control(w); *res = 1; } else *res = 0; return true;   /* TCM_SETITEM */
    case 0x1305: case 0x133C: {                                                     /* TCM_GETITEM */
        if ((int)wp >= t->n) { *res = 0; return true; }
        uint8_t *ti = (uint8_t *)lp; DWORD mask = *(DWORD *)ti; size_t P8 = sizeof(void *);
        size_t o_text = (12 + P8 - 1) & ~(P8 - 1), o_img = o_text + P8 + 4, o_lp = (o_img + 4 + P8 - 1) & ~(P8 - 1);
        if (mask & 1) cc_text_out(t->it[wp].text, *(void **)(ti + o_text), *(int *)(ti + o_text + P8), m == 0x133C);
        if (mask & 2) *(int *)(ti + o_img) = t->it[wp].image;
        if (mask & 8) *(LPARAM *)(ti + o_lp) = t->it[wp].data;
        *res = 1; return true; }
    case 0x1304: *res = t->n; return true;                                          /* TCM_GETITEMCOUNT */
    case 0x1308: if ((int)wp < t->n) { memmove(&t->it[wp], &t->it[wp + 1], (t->n - wp - 1) * sizeof(tabitem_t)); t->n--; if (t->sel >= t->n) t->sel = t->n - 1; draw_control(w); } *res = 1; return true;
    case 0x1309: t->n = 0; t->sel = -1; draw_control(w); *res = 1; return true;     /* TCM_DELETEALLITEMS */
    case 0x130B: *res = t->sel; return true;                                        /* TCM_GETCURSEL */
    case 0x130C: { int o = t->sel; if ((int)wp < t->n) t->sel = (int)wp; draw_control(w); *res = o; return true; }   /* TCM_SETCURSEL */
    case 0x132F: *res = t->sel; return true;                                        /* TCM_GETCURFOCUS */
    case 0x1330: if ((int)wp < t->n) t->sel = (int)wp; draw_control(w); *res = 0; return true;
    case 0x1328: { RECT32 *r = (RECT32 *)lp; int th = tab_h(w); if (wp) { r->t -= th + 2; r->l -= 2; r->r += 2; r->b += 2; } else { r->t += th + 2; r->l += 2; r->r -= 2; r->b -= 2; } *res = 0; return true; }   /* TCM_ADJUSTRECT */
    case 0x130A: { RECT32 *r = (RECT32 *)lp; if ((int)wp >= t->n || !r) { *res = 0; return true; } r->l = tab_x(w, (int)wp); r->r = r->l + text_width(ctl_font(w), t->it[wp].text) + 16; r->t = 0; r->b = tab_h(w); *res = 1; return true; }
    case 0x1303: { HANDLE o = t->il; t->il = lp; *res = o; return true; }            /* TCM_SETIMAGELIST */
    case 0x1302: *res = t->il; return true;
    case 0x130D: { struct { LONG x, y; UINT flags; } *ht = (void *)lp; int hit = -1; if (ht) { ht->flags = 0; if (ht->y >= 0 && ht->y < tab_h(w)) for (int i = 0; i < t->n; i++) { int x = tab_x(w, i), tw = text_width(ctl_font(w), t->it[i].text) + 16; if (ht->x >= x && ht->x < x + tw) { hit = i; ht->flags = 6; break; } } } *res = hit; return true; }   /* TCM_HITTEST */
    case 0x132C: *res = 1; return true;                                             /* TCM_GETROWCOUNT */
    case 0x1329: case 0x132A: case 0x132B: case 0x1334: case 0x1335: *res = 0; return true;
    }
    return false;
}
static bool tab_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    if (type != ME_DOWN || !(btn & MB_LEFT) || ly >= tab_h(w)) return true;
    tab_t *t = TABC(w);
    for (int i = 0; i < t->n; i++) {
        int x = tab_x(w, i), tw = text_width(ctl_font(w), t->it[i].text) + 16;
        if (lx >= x && lx < x + tw && i != t->sel) {
            NMHDR32 nm;
            if (notify_parent_sz(w, -552, &nm, sizeof nm)) return true;                          /* TCN_SELCHANGING: TRUE keeps the old tab */
            t->sel = i; draw_control(w);
            notify_parent_sz(w, -551, &nm, sizeof nm);                                           /* TCN_SELCHANGE */
            return true;
        }
    }
    return true;
}

/* ================================================================ list view */
typedef struct { char text[96]; int width, fmt; } lvcol_t;
typedef struct { char **sub; int nsub; LPARAM data; int image; UINT state; } lvitem_t;
typedef struct { lvcol_t col[32]; int ncol; lvitem_t *it; int n, cap, top, focus, anchor; HANDLE il, il_small; DWORD ex; uint32_t bk, fg, tbk; bool owner; int sort_col; } lv_t;
static lv_t *LV(w32win_t *w) { if (!w->cc) { lv_t *v = kzalloc(sizeof *v); v->focus = -1; v->anchor = -1; v->bk = 0xFFFFFFFF; v->fg = 0xFFFFFFFF; w->cc = v; } return w->cc; }
static bool lv_report(w32win_t *w) { return (w->style & 3) == 1; }                  /* LVS_REPORT */
static int lv_row_h(w32win_t *w) { lv_t *v = LV(w); imglist_t *l = IL(v->il_small); return MAX(font_height(ctl_font(w)) + 4, l ? l->cy + 2 : 0); }
static int lv_head_h(w32win_t *w) { return lv_report(w) && !(w->style & 0x4000) ? font_height(ctl_font(w)) + 8 : 0; }   /* LVS_NOCOLUMNHEADER */
static int lv_visible(w32win_t *w) { return MAX(1, (w->h - 4 - lv_head_h(w)) / lv_row_h(w)); }
static const char *lv_text(lv_t *v, int i, int sub) { lvitem_t *it = &v->it[i]; return sub < it->nsub && it->sub[sub] ? it->sub[sub] : ""; }
static void lv_set_text(lvitem_t *it, int sub, const char *s) {
    if (sub >= it->nsub) { int n = sub + 1; it->sub = krealloc(it->sub, n * sizeof(char *)); for (int k = it->nsub; k < n; k++) it->sub[k] = NULL; it->nsub = n; }
    kfree(it->sub[sub]); it->sub[sub] = strdup(s);
}
static void draw_listview(w32win_t *w, canvas_t *s, rect_t r, int f) {
    lv_t *v = LV(w);
    uint32_t bg = v->bk != 0xFFFFFFFF ? v->bk : T.window_bg, fg = v->fg != 0xFFFFFFFF ? v->fg : T.text;
    draw_sunken_box(s, r, bg);
    rect_t in = R(r.x + 2, r.y + 2, r.w - 4, r.h - 4);
    rect_t o = canvas_push_clip(s, in);
    int y = in.y, hh = lv_head_h(w), rh = lv_row_h(w);
    imglist_t *sil = IL(v->il_small);
    if (hh) {
        int x = in.x;
        for (int c = 0; c < v->ncol; c++) {
            fill_rect(s, x, y, v->col[c].width, hh, T.face); bevel_deep(s, x, y, v->col[c].width, hh, true);
            draw_text(s, f, x + 6, y + (hh - font_height(f)) / 2, v->col[c].text, T.text);
            x += v->col[c].width;
        }
        if (x < in.x + in.w) { fill_rect(s, x, y, in.x + in.w - x, hh, T.face); bevel_deep(s, x, y, in.x + in.w - x, hh, true); }
        y += hh;
    }
    bool full = (v->ex & 0x20) != 0;                                               /* LVS_EX_FULLROWSELECT */
    for (int i = v->top; i < v->n && y < in.y + in.h; i++, y += rh) {
        lvitem_t *it = &v->it[i]; bool sel = it->state & 2;
        bool active = focus_win == w || (w->style & 8);                            /* LVS_SHOWSELALWAYS */
        int x = in.x;
        int ncols = lv_report(w) ? MAX(v->ncol, 1) : 1;
        for (int c = 0; c < ncols; c++) {
            int cw = lv_report(w) && v->ncol ? v->col[c].width : in.w;
            int tx = x + 4;
            if (c == 0 && sil && it->image >= 0 && it->image < sil->n) {
                for (int yy = 0; yy < sil->cy; yy++) for (int xx = 0; xx < sil->cx; xx++) { uint32_t p = sil->strip->px[(size_t)yy * sil->strip->stride + it->image * sil->cx + xx]; if (p >> 24) put_pixel(s, tx + xx, y + (rh - sil->cy) / 2 + yy, p); }
                tx += sil->cx + 3;
            }
            if (v->ex & 4 && c == 0) { draw_check(s, tx, y + (rh - 13) / 2, (it->state >> 12) == 2, false); tx += 16; }   /* LVS_EX_CHECKBOXES */
            const char *t = lv_text(v, i, c);
            int tw = text_width(f, t);
            if (sel && (c == 0 || full)) fill_rect(s, c == 0 ? tx - 2 : x, y, full ? cw - (c == 0 ? tx - 2 - x : 0) : tw + 4, rh, active ? T.select : T.face);
            rect_t co = canvas_push_clip(s, R(x, y, cw - 2, rh));
            int fmt = lv_report(w) && c < v->ncol ? v->col[c].fmt & 3 : 0;
            int px = fmt == 1 ? x + cw - 6 - tw : fmt == 2 ? x + (cw - tw) / 2 : tx;
            draw_text(s, f, px, y + (rh - font_height(f)) / 2, t, sel && (c == 0 || full) && active ? T.select_text : fg);
            s->clip = co;
            if (i == v->focus && focus_win == w && c == 0) dotted_rect(s, tx - 2, y, (full ? cw - (tx - 2 - x) : tw + 4), rh, T.text);
            x += cw;
        }
        if (v->ex & 1) hline(s, in.x, y + rh - 1, in.w, mix(bg, T.face_dark, 80));  /* LVS_EX_GRIDLINES */
    }
    s->clip = o;
    int vis = lv_visible(w);
    if (v->n > vis) draw_scrollbar(s, R(r.x + r.w - 18, r.y + 2 + hh, 16, r.h - 4 - hh), v->n, vis, v->top, true);
}
static void lv_changed(w32win_t *w, int i, UINT olds, UINT news) {
    lv_t *v = LV(w);
    struct { NMHDR32 h; int item, sub; UINT nstate, ostate, changed; LONG x, y; LPARAM lp; } nm;
    memset(&nm, 0, sizeof nm); nm.item = i; nm.nstate = news; nm.ostate = olds; nm.changed = 8; nm.lp = i >= 0 && i < v->n ? v->it[i].data : 0;
    notify_parent_sz(w, -101, &nm.h, sizeof nm);                                                 /* LVN_ITEMCHANGED */
}
static void lv_select(w32win_t *w, int i, bool only) {
    lv_t *v = LV(w);
    if (only || (w->style & 4)) for (int k = 0; k < v->n; k++) if (k != i && (v->it[k].state & 2)) { UINT o = v->it[k].state; v->it[k].state &= ~3u; lv_changed(w, k, o, v->it[k].state); }   /* LVS_SINGLESEL */
    if (i >= 0 && i < v->n) { UINT o = v->it[i].state; v->it[i].state |= 3; v->focus = i; if (o != v->it[i].state) lv_changed(w, i, o, v->it[i].state); }
    int vis = lv_visible(w);
    if (v->focus >= 0) { if (v->focus < v->top) v->top = v->focus; if (v->focus >= v->top + vis) v->top = v->focus - vis + 1; }
    draw_control(w);
}
/* LVITEM: mask, iItem, iSubItem, state, stateMask, pszText, cchTextMax, iImage, lParam */
typedef struct { UINT mask; int item, sub; UINT state, smask; void *text; int cch, image; LPARAM lp; } LVITEM32;
typedef struct { UINT mask; int fmt, cx; void *text; int cch, sub, image, order; } LVCOL32;
static void lv_apply(w32win_t *w, lvitem_t *it, const LVITEM32 *li, bool wide) {
    if (li->mask & 1) { char t[512]; if ((intptr_t)li->text == -1) t[0] = 0; else cc_text_in(w, li->text, wide, t, sizeof t); lv_set_text(it, li->sub, t); }
    if (li->sub) return;
    if (li->mask & 2) it->image = li->image;
    if (li->mask & 4) it->data = li->lp;
    if (li->mask & 8) it->state = (it->state & ~li->smask) | (li->state & li->smask);
}
static bool listview_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    lv_t *v = LV(w);
    switch (m) {
    case 0x101B: case 0x1061: {                                                     /* LVM_INSERTCOLUMN */
        const LVCOL32 *c = (const LVCOL32 *)lp; if (v->ncol >= 32 || !c) { *res = -1; return true; }
        int i = clampi((int)wp, 0, v->ncol); memmove(&v->col[i + 1], &v->col[i], (v->ncol - i) * sizeof(lvcol_t)); memset(&v->col[i], 0, sizeof(lvcol_t)); v->ncol++;
        if (c->mask & 4) cc_text_in(w, c->text, m == 0x1061, v->col[i].text, sizeof v->col[i].text);
        v->col[i].width = (c->mask & 2) ? c->cx : 100; v->col[i].fmt = (c->mask & 1) ? c->fmt : 0;
        draw_control(w); *res = i; return true; }
    case 0x101A: case 0x1060: {                                                     /* LVM_SETCOLUMN */
        const LVCOL32 *c = (const LVCOL32 *)lp; if ((int)wp >= v->ncol || !c) { *res = 0; return true; }
        if (c->mask & 4) cc_text_in(w, c->text, m == 0x1060, v->col[wp].text, sizeof v->col[wp].text);
        if (c->mask & 2) v->col[wp].width = c->cx; if (c->mask & 1) v->col[wp].fmt = c->fmt;
        draw_control(w); *res = 1; return true; }
    case 0x1019: case 0x105F: { LVCOL32 *c = (LVCOL32 *)lp; if ((int)wp >= v->ncol || !c) { *res = 0; return true; } if (c->mask & 2) c->cx = v->col[wp].width; if (c->mask & 1) c->fmt = v->col[wp].fmt; if (c->mask & 4) cc_text_out(v->col[wp].text, c->text, c->cch, m == 0x105F); *res = 1; return true; }   /* LVM_GETCOLUMN */
    case 0x101C: if ((int)wp < v->ncol) { memmove(&v->col[wp], &v->col[wp + 1], (v->ncol - wp - 1) * sizeof(lvcol_t)); v->ncol--; draw_control(w); } *res = 1; return true;   /* LVM_DELETECOLUMN */
    case 0x101D: *res = (int)wp < v->ncol ? v->col[wp].width : 0; return true;       /* LVM_GETCOLUMNWIDTH */
    case 0x101E: if ((int)wp < v->ncol) { int cw = (int16_t)LOWORD(lp); v->col[wp].width = cw < 0 ? (cw == -2 ? text_width(ctl_font(w), v->col[wp].text) + 16 : MAX(60, w->w - 24)) : cw; draw_control(w); } *res = 1; return true;   /* LVM_SETCOLUMNWIDTH */
    case 0x1007: case 0x104D: {                                                     /* LVM_INSERTITEM */
        const LVITEM32 *li = (const LVITEM32 *)lp; if (!li) { *res = -1; return true; }
        if (v->n >= v->cap) { v->cap = v->cap * 2 + 32; v->it = krealloc(v->it, v->cap * sizeof(lvitem_t)); }
        int i = clampi(li->item, 0, v->n);
        memmove(&v->it[i + 1], &v->it[i], (v->n - i) * sizeof(lvitem_t)); memset(&v->it[i], 0, sizeof(lvitem_t)); v->n++;
        v->it[i].image = -1;
        LVITEM32 x = *li; x.sub = 0; lv_apply(w, &v->it[i], &x, m == 0x104D);
        if (v->focus >= i && v->focus >= 0) v->focus++;
        draw_control(w); *res = i; return true; }
    case 0x1006: case 0x104C: case 0x102E: case 0x1074: {                           /* LVM_SETITEM, LVM_SETITEMTEXT */
        const LVITEM32 *li = (const LVITEM32 *)lp; int i = (m == 0x102E || m == 0x1074) ? (int)wp : li ? li->item : -1;
        if (!li || i < 0 || i >= v->n) { *res = 0; return true; }
        LVITEM32 x = *li; if (m == 0x102E || m == 0x1074) x.mask = 1;
        lv_apply(w, &v->it[i], &x, m == 0x104C || m == 0x1074);
        draw_control(w); *res = 1; return true; }
    case 0x1005: case 0x104B: case 0x102D: case 0x1073: {                           /* LVM_GETITEM, LVM_GETITEMTEXT */
        LVITEM32 *li = (LVITEM32 *)lp; int i = (m == 0x102D || m == 0x1073) ? (int)wp : li ? li->item : -1;
        if (!li || i < 0 || i >= v->n) { *res = 0; return true; }
        UINT mask = (m == 0x102D || m == 0x1073) ? 1 : li->mask;
        const char *t = lv_text(v, i, li->sub);
        if (mask & 1) cc_text_out(t, li->text, li->cch, m == 0x104B || m == 0x1073);
        if (mask & 2) li->image = v->it[i].image; if (mask & 4) li->lp = v->it[i].data; if (mask & 8) li->state = v->it[i].state & li->smask;
        *res = (m == 0x102D || m == 0x1073) ? (LRESULT)strlen(t) : 1; return true; }
    case 0x1004: *res = v->n; return true;                                          /* LVM_GETITEMCOUNT */
    case 0x1008: if ((int)wp < v->n && (int)wp >= 0) { lvitem_t *it = &v->it[wp]; for (int k = 0; k < it->nsub; k++) kfree(it->sub[k]); kfree(it->sub); memmove(&v->it[wp], &v->it[wp + 1], (v->n - wp - 1) * sizeof(lvitem_t)); v->n--; if (v->focus >= v->n) v->focus = v->n - 1; draw_control(w); *res = 1; } else *res = 0; return true;
    case 0x1009: for (int i = 0; i < v->n; i++) { for (int k = 0; k < v->it[i].nsub; k++) kfree(v->it[i].sub[k]); kfree(v->it[i].sub); } v->n = 0; v->top = 0; v->focus = -1; draw_control(w); *res = 1; return true;
    case 0x100C: {                                                                  /* LVM_GETNEXTITEM */
        UINT fl = (UINT)lp; int start = (int)wp;
        for (int i = start + 1; i < v->n; i++) { if ((fl & 2) && !(v->it[i].state & 2)) continue; if ((fl & 1) && !(v->it[i].state & 1)) continue; *res = i; return true; }
        *res = -1; return true; }
    case 0x102B: {                                                                  /* LVM_SETITEMSTATE: wp -1 = all */
        const LVITEM32 *li = (const LVITEM32 *)lp; if (!li) { *res = 0; return true; }
        int a = (int)wp < 0 ? 0 : (int)wp, b = (int)wp < 0 ? v->n : MIN((int)wp + 1, v->n);
        for (int i = a; i < b; i++) { UINT o = v->it[i].state; v->it[i].state = (o & ~li->smask) | (li->state & li->smask); if (li->state & li->smask & 1) v->focus = i; if (o != v->it[i].state) lv_changed(w, i, o, v->it[i].state); }
        draw_control(w); *res = 1; return true; }
    case 0x102C: *res = (int)wp >= 0 && (int)wp < v->n ? v->it[wp].state & (UINT)lp : 0; return true;   /* LVM_GETITEMSTATE */
    case 0x1032: { int c = 0; for (int i = 0; i < v->n; i++) if (v->it[i].state & 2) c++; *res = c; return true; }   /* LVM_GETSELECTEDCOUNT */
    case 0x1013: { int i = (int)wp, vis = lv_visible(w); if (i >= 0 && i < v->n) { if (i < v->top) v->top = i; if (i >= v->top + vis) v->top = i - vis + 1; draw_control(w); } *res = 1; return true; }   /* LVM_ENSUREVISIBLE */
    case 0x1027: *res = v->top; return true;                                        /* LVM_GETTOPINDEX */
    case 0x1028: *res = lv_visible(w); return true;                                 /* LVM_GETCOUNTPERPAGE */
    case 0x1036: { DWORD o = v->ex; v->ex = wp ? (v->ex & ~(DWORD)wp) | ((DWORD)lp & (DWORD)wp) : (DWORD)lp; draw_control(w); *res = o; return true; }   /* LVM_SETEXTENDEDLISTVIEWSTYLE */
    case 0x1037: *res = v->ex; return true;
    case 0x1003: { HANDLE o; if (wp == 1) { o = v->il_small; v->il_small = lp; } else { o = v->il; v->il = lp; if (!v->il_small && wp == 0) {} } draw_control(w); *res = o; return true; }   /* LVM_SETIMAGELIST */
    case 0x1002: *res = wp == 1 ? v->il_small : v->il; return true;
    case 0x1001: v->bk = lp == 0xFFFFFFFF ? 0xFFFFFFFF : cref((COLORREF)lp); draw_control(w); *res = 1; return true;   /* LVM_SETBKCOLOR */
    case 0x1024: v->fg = cref((COLORREF)lp); draw_control(w); *res = 1; return true; /* LVM_SETTEXTCOLOR */
    case 0x1026: v->tbk = cref((COLORREF)lp); *res = 1; return true;                 /* LVM_SETTEXTBKCOLOR */
    case 0x1000: *res = v->bk == 0xFFFFFFFF ? colref(T.window_bg) : colref(v->bk); return true;
    case 0x102F: if (w->style & 0x1000) { v->owner = true; int n = (int)wp; if (n > v->cap) { v->cap = n; v->it = krealloc(v->it, v->cap * sizeof(lvitem_t)); } for (int i = v->n; i < n; i++) { memset(&v->it[i], 0, sizeof(lvitem_t)); v->it[i].image = -1; } v->n = n; draw_control(w); } *res = 1; return true;   /* LVM_SETITEMCOUNT */
    case 0x100E: {                                                                  /* LVM_GETITEMRECT */
        RECT32 *r = (RECT32 *)lp; int i = (int)wp; if (!r || i < 0 || i >= v->n) { *res = 0; return true; }
        int y = 2 + lv_head_h(w) + (i - v->top) * lv_row_h(w), code = r->t, rh = lv_row_h(w);
        int x = 2, cw = lv_report(w) && v->ncol ? v->col[0].width : w->w - 4;
        if (code == 1) { r->l = x + 2; r->r = x + 20; r->t = y + 2; r->b = y + rh - 2; }
        else if (code == 2) { r->l = x + 20; r->r = x + cw; r->t = y + 2; r->b = y + rh - 2; }
        else { r->l = x; r->r = w->w - 2; r->t = y; r->b = y + rh; }
        *res = 1; return true; }
    case 0x1038: {                                                                  /* LVM_GETSUBITEMRECT */
        RECT32 *r = (RECT32 *)lp; int i = (int)wp; if (!r || i < 0 || i >= v->n) { *res = 0; return true; }
        int sub = r->l, y = 2 + lv_head_h(w) + (i - v->top) * lv_row_h(w);
        if (!lv_report(w)) { r->l = 2; r->r = w->w - 2; }
        else { int x = 2; for (int c = 0; c < sub && c < v->ncol; c++) x += v->col[c].width; r->l = x; r->r = x + (sub >= 0 && sub < v->ncol ? v->col[sub].width : 80); }
        r->t = y; r->b = y + lv_row_h(w); *res = 1; return true; }
    case 0x1012: case 0x1039: {                                                     /* LVM_HITTEST, LVM_SUBITEMHITTEST */
        struct { LONG x, y; UINT flags; int item, sub; } *h = (void *)lp;
        int row = (h->y - 2 - lv_head_h(w)) / lv_row_h(w) + v->top;
        h->item = h->y > 2 + lv_head_h(w) && row >= 0 && row < v->n ? row : -1; h->flags = h->item >= 0 ? 0xE : 1; h->sub = 0;
        if (h->item >= 0 && lv_report(w)) { int x = 2; for (int c = 0; c < v->ncol; c++) { if (h->x >= x && h->x < x + v->col[c].width) { h->sub = c; break; } x += v->col[c].width; } }
        *res = h->item; return true; }
    case 0x1030: case 0x1051: {                                                     /* LVM_SORTITEMS(EX): a stable insertion sort with the program's comparer */
        int (WINAPI *cmp)(LPARAM, LPARAM, LPARAM) = (void *)lp;
        for (int i = 1; i < v->n; i++) for (int j = i; j > 0; j--) {
            LPARAM a = m == 0x1030 ? v->it[j - 1].data : (LPARAM)(j - 1);
            LPARAM b = m == 0x1030 ? v->it[j].data : (LPARAM)j;
            int c = WOW_CB((void *)cmp) ? (int)wow_call3((void *)cmp, (uintptr_t)a, (uintptr_t)b, (uintptr_t)wp)
                                        : cmp(a, b, wp);
            if (c <= 0) break;
            lvitem_t t = v->it[j]; v->it[j] = v->it[j - 1]; v->it[j - 1] = t;
        }
        draw_control(w); *res = 1; return true; }
    case 0x100D: case 0x1053: {                                                     /* LVM_FINDITEM: by text or lParam */
        struct { UINT flags; void *str; LPARAM lp; } *fi = (void *)lp; char want[256]; cc_text_in(w, fi->str, m == 0x1053, want, sizeof want);
        for (int i = (int)wp + 1; i < v->n; i++) { if ((fi->flags & 1) && v->it[i].data == fi->lp) { *res = i; return true; } if ((fi->flags & 2) && !strcasecmp(lv_text(v, i, 0), want)) { *res = i; return true; } if ((fi->flags & 8) && !strncasecmp(lv_text(v, i, 0), want, strlen(want))) { *res = i; return true; } }
        *res = -1; return true; }
    case 0x101F: *res = 0; return true;                                             /* LVM_GETHEADER: none of its own */
    case 0x1014: { int dy = (int)lp / lv_row_h(w); v->top = clampi(v->top + dy, 0, MAX(0, v->n - lv_visible(w))); draw_control(w); *res = 1; return true; }   /* LVM_SCROLL */
    case 0x1015: case 0x1029: case 0x1011: case 0x103C: case 0x1050: *res = 1; return true;   /* redraw, arrange, image positions, ... */
    case 0x1017: case 0x1018: *res = 0; return true;                                 /* LVM_EDITLABEL: no in-place editing */
    case 0x1035: case 0x108F: *res = 0; return true;                                 /* LVM_SETVIEW: report kept */
    }
    return false;
}
static bool listview_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    lv_t *v = LV(w);
    int hh = lv_head_h(w), rh = lv_row_h(w);
    if (type == ME_WHEEL) { v->top = clampi(v->top + (btn > 0 ? -3 : 3), 0, MAX(0, v->n - lv_visible(w))); draw_control(w); return true; }
    if (type != ME_DOWN && type != ME_DBLCLICK) return true;
    if (focus_win != w) { w32win_t *o = focus_win; focus_win = w; if (o && o->ctl) draw_control(o); }
    if (lx >= w->w - 20 && v->n > lv_visible(w)) {                                  /* the scroll bar */
        v->top = clampi(ly < w->h / 2 ? v->top - lv_visible(w) : v->top + lv_visible(w), 0, MAX(0, v->n - lv_visible(w))); draw_control(w); return true;
    }
    if (ly < 2 + hh) {                                                              /* a header click: LVN_COLUMNCLICK */
        int x = 2; for (int c = 0; c < v->ncol; c++) { if (lx >= x && lx < x + v->col[c].width) { struct { NMHDR32 h; int item, sub; UINT a, b, c; LONG px, py; LPARAM lp; } nm; memset(&nm, 0, sizeof nm); nm.item = -1; nm.sub = c; notify_parent_sz(w, -108, &nm.h, sizeof nm); break; } x += v->col[c].width; }
        return true;
    }
    int row = (ly - 2 - hh) / rh + v->top;
    struct { NMHDR32 h; int item, sub; LONG x, y; UINT newst, oldst, changed; LPARAM lp; UINT keys; } nmia;
    memset(&nmia, 0, sizeof nmia); nmia.x = lx; nmia.y = ly;
    if (row >= 0 && row < v->n) {
        if ((v->ex & 4) && lx < 22) { UINT o = v->it[row].state; v->it[row].state ^= 0x3000; if (!(v->it[row].state & 0x3000)) v->it[row].state |= 0x1000; lv_changed(w, row, o, v->it[row].state); draw_control(w); }
        bool ctrl = keystate[0x11] & 0x80;
        if (ctrl && !(w->style & 4)) { UINT o = v->it[row].state; v->it[row].state ^= 2; v->focus = row; lv_changed(w, row, o, v->it[row].state); draw_control(w); }
        else lv_select(w, row, true);
        nmia.item = row;
    } else { lv_select(w, -1, true); nmia.item = -1; }
    notify_parent_sz(w, (btn & MB_RIGHT) ? (type == ME_DBLCLICK ? -6 : -5) : (type == ME_DBLCLICK ? -3 : -2), &nmia.h, sizeof nmia);   /* NM_CLICK / NM_DBLCLK / NM_RCLICK / NM_RDBLCLK */
    return true;
}
static bool listview_key(w32win_t *w, key_event_t *e) {
    lv_t *v = LV(w);
    if (!e->pressed) return true;
    int k = e->key, f = v->focus < 0 ? 0 : v->focus, vis = lv_visible(w);
    if (k == KEY_UP) f--; else if (k == KEY_DOWN) f++; else if (k == KEY_PGUP) f -= vis; else if (k == KEY_PGDN) f += vis; else if (k == KEY_HOME) f = 0; else if (k == KEY_END) f = v->n - 1;
    else if (k == '\n' || k == '\r') { NMHDR32 nm; notify_parent_sz(w, -4, &nm, sizeof nm); return true; }   /* NM_RETURN */
    else { struct { NMHDR32 h; WORD vk; UINT flags; } kd; memset(&kd, 0, sizeof kd); kd.vk = k == KEY_DELETE ? 0x2E : (k >= 'a' && k <= 'z') ? k - 32 : k; notify_parent_sz(w, -155, &kd.h, sizeof kd); return true; }   /* LVN_KEYDOWN */
    if (v->n) lv_select(w, clampi(f, 0, v->n - 1), true);
    return true;
}

/* ================================================================ common controls: header, calendar, date picker, IP address, hotkey, link, tooltips */
typedef struct { WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } CC_SYSTIME;
static bool cc_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static int cc_dim(int y, int m) { static const int d[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 }; if (m < 1 || m > 12) return 30; return (m == 2 && cc_leap(y)) ? 29 : d[m - 1]; }
static int cc_dow(int y, int m, int d) {
    static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3) y--;
    int w = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
    return w < 0 ? w + 7 : w;
}
static void cc_now(CC_SYSTIME *st) {
    rtc_time_t t; rtc_now(&t); memset(st, 0, sizeof *st);
    st->wYear = (WORD)t.year; st->wMonth = (WORD)t.month; st->wDay = (WORD)t.day;
    st->wHour = (WORD)t.hour; st->wMinute = (WORD)t.minute; st->wSecond = (WORD)t.second;
    st->wDayOfWeek = (WORD)cc_dow(st->wYear, st->wMonth, st->wDay);
}
static void cc_norm_date(CC_SYSTIME *st) {
    if (st->wMonth < 1) st->wMonth = 1; if (st->wMonth > 12) st->wMonth = 12;
    int dim = cc_dim(st->wYear, st->wMonth);
    if (st->wDay < 1) st->wDay = 1; if (st->wDay > dim) st->wDay = (WORD)dim;
    st->wDayOfWeek = (WORD)cc_dow(st->wYear, st->wMonth, st->wDay);
}
static int cc_cmp_date(CC_SYSTIME *a, CC_SYSTIME *b) {
    if (a->wYear != b->wYear) return (int)a->wYear - (int)b->wYear;
    if (a->wMonth != b->wMonth) return (int)a->wMonth - (int)b->wMonth;
    if (a->wDay != b->wDay) return (int)a->wDay - (int)b->wDay;
    if (a->wHour != b->wHour) return (int)a->wHour - (int)b->wHour;
    if (a->wMinute != b->wMinute) return (int)a->wMinute - (int)b->wMinute;
    return (int)a->wSecond - (int)b->wSecond;
}
static void cc_add_month(CC_SYSTIME *st, int delta) {
    int m = (int)st->wMonth - 1 + delta, y = (int)st->wYear + m / 12;
    m %= 12; if (m < 0) { m += 12; y--; }
    st->wYear = (WORD)y; st->wMonth = (WORD)(m + 1); cc_norm_date(st);
}
static void cc_add_day(CC_SYSTIME *st, int delta) {
    while (delta > 0) { st->wDay++; int dim = cc_dim(st->wYear, st->wMonth); if (st->wDay > dim) { st->wDay = 1; cc_add_month(st, 1); } st->wDayOfWeek = (WORD)cc_dow(st->wYear, st->wMonth, st->wDay); delta--; }
    while (delta < 0) { if (st->wDay > 1) st->wDay--; else { cc_add_month(st, -1); st->wDay = (WORD)cc_dim(st->wYear, st->wMonth); } st->wDayOfWeek = (WORD)cc_dow(st->wYear, st->wMonth, st->wDay); delta++; }
}
static const char *const cc_months[12] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
static const char *const cc_months_short[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
static const char *const cc_dows[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const cc_dows_short[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *const cc_dows_2[7] = { "Su", "Mo", "Tu", "We", "Th", "Fr", "Sa" };

/* ================================================================ header control */
typedef struct { char text[96]; int width, fmt, image; LPARAM lparam; UINT state; } hdcol_t;
typedef struct { hdcol_t col[32]; int n; HANDLE il; int hot, pressed, drag, drag_x, drag_w; } hdr_t;
typedef struct { UINT mask; int cxy; void *pszText; void *hbm; int cchTextMax; int fmt; LPARAM lParam; int iImage, iOrder; UINT type; void *pvFilter; UINT state; } HDITEM_;
typedef struct { RECT32 *prc; void *pwpos; } HDLAYOUT_;
typedef struct { LONG x, y; UINT flags; int iItem; } HDHITTEST_;
typedef struct { uintptr_t hwnd, id; UINT code; int iItem, iButton; HDITEM_ item; } NMHEADER_;
typedef struct { void *hwnd, *after; int x, y, cx, cy; UINT flags; } WINPOS32;
static hdr_t *HDR(w32win_t *w) { if (!w->cc) w->cc = kzalloc(sizeof(hdr_t)); return w->cc; }
static int hdr_h(w32win_t *w) { return MAX(18, font_height(ctl_font(w)) + 8); }
static int hdr_x(hdr_t *t, int idx) { int x = 0; for (int i = 0; i < idx && i < t->n; i++) x += t->col[i].width; return x; }
static void hdr_rect(hdr_t *t, int i, rect_t *o) { if (i < 0 || i >= t->n) { *o = R(0, 0, 0, 0); return; } *o = R(hdr_x(t, i), 0, t->col[i].width, 0); }
static void draw_header(w32win_t *w, canvas_t *s, rect_t r, int f) {
    hdr_t *t = HDR(w); int hh = r.h;
    fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    int x = r.x;
    for (int i = 0; i < t->n; i++) {
        hdcol_t *c = &t->col[i];
        int cw = MIN(c->width, r.x + r.w - x); if (cw <= 0) break;
        fill_rect(s, x, r.y, cw, hh, t->pressed == i ? T.face_dark : T.face);
        bevel_deep(s, x, r.y, cw, hh, t->pressed != i);
        int tx = x + 6;
        if (t->il && c->image >= 0) {
            imglist_t *il = IL(t->il);
            if (il && c->image < il->n) {
                for (int yy = 0; yy < il->cy && yy < hh - 2; yy++) for (int xx = 0; xx < il->cx && tx + xx < x + cw - 2; xx++) {
                    uint32_t p = il->strip->px[(size_t)yy * il->strip->stride + c->image * il->cx + xx];
                    if (p >> 24) put_pixel(s, tx + xx, r.y + (hh - il->cy) / 2 + yy, p);
                }
                tx += il->cx + 4;
            }
        }
        int avail = cw - (tx - x) - 12; if (avail < 0) avail = 0;
        const char *txt = c->text; int len = (int)strlen(txt);
        if (avail > 0 && text_width(f, txt) > avail) { int n = text_fit_chars(f, txt, avail); len = n; }
        int tw = text_width_n(f, txt, len);
        int fmt = c->fmt & 3;
        int dx = fmt == 1 ? x + cw - 6 - tw : fmt == 2 ? x + (cw - tw) / 2 : tx;
        rect_t co = canvas_push_clip(s, R(x + 2, r.y + 1, MAX(0, cw - 4), hh - 2));
        draw_text_n(s, f, dx, r.y + (hh - font_height(f)) / 2, txt, len, w->enabled ? T.text : T.gray_text);
        if (c->fmt & 0x400) { int ax = x + cw - 10, ay = r.y + hh / 2; for (int k = 0; k < 4; k++) hline(s, ax - k, ay - 2 + k, 2 * k + 1, T.text); }
        else if (c->fmt & 0x200) { int ax = x + cw - 10, ay = r.y + hh / 2; for (int k = 0; k < 4; k++) hline(s, ax - k, ay + 2 - k, 2 * k + 1, T.text); }
        s->clip = co;
        x += cw;
    }
}
static int hdr_hit(w32win_t *w, int lx, int *divider) {
    hdr_t *t = HDR(w); int x = 0, div = -1;
    for (int i = 0; i < t->n; i++) {
        int nx = x + t->col[i].width;
        if (lx >= x && lx < nx) {
            if (divider) *divider = (lx >= nx - 4 && i < t->n - 1) ? i : -1;
            return i;
        }
        x = nx;
    }
    if (divider) *divider = -1;
    return -1;
}
static bool header_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    hdr_t *t = HDR(w);
    switch (m) {
    case 0x1200: *res = t->n; return true;   /* HDM_GETITEMCOUNT */
    case 0x1201: case 0x120A: {              /* INSERTITEM A/W */
        if (t->n >= 32 || !lp) { *res = -1; return true; }
        HDITEM_ *hi = (HDITEM_ *)lp; int i = (int)wp; if (i < 0 || i > t->n) i = t->n;
        memmove(&t->col[i + 1], &t->col[i], (t->n - i) * sizeof(hdcol_t)); memset(&t->col[i], 0, sizeof(hdcol_t)); t->n++;
        hdcol_t *c = &t->col[i]; c->width = 80; c->image = 0; c->fmt = 0x4000;
        if (hi->mask & 1) c->width = hi->cxy > 0 ? hi->cxy : 1;
        if (hi->mask & 2) cc_text_in(w, hi->pszText, m == 0x120A, c->text, sizeof c->text);
        if (hi->mask & 4) c->fmt = hi->fmt;
        if (hi->mask & 8) c->lparam = hi->lParam;
        if (hi->mask & 0x20) c->image = hi->iImage;
        if (hi->mask & 0x200) c->state = hi->state;
        draw_control(w); *res = i; return true; }
    case 0x1202: { int i = (int)wp; if (i >= 0 && i < t->n) { memmove(&t->col[i], &t->col[i + 1], (t->n - i - 1) * sizeof(hdcol_t)); t->n--; draw_control(w); *res = 1; } else *res = 0; return true; }   /* DELETEITEM */
    case 0x1203: case 0x120B: {              /* GETITEM A/W */
        int i = (int)wp; HDITEM_ *hi = (HDITEM_ *)lp; if (!hi || i < 0 || i >= t->n) { *res = 0; return true; }
        hdcol_t *c = &t->col[i];
        if (hi->mask & 1) hi->cxy = c->width;
        if (hi->mask & 2) cc_text_out(c->text, hi->pszText, hi->cchTextMax > 0 ? hi->cchTextMax : 96, m == 0x120B);
        if (hi->mask & 4) hi->fmt = c->fmt;
        if (hi->mask & 8) hi->lParam = c->lparam;
        if (hi->mask & 0x20) hi->iImage = c->image;
        if (hi->mask & 0x80) hi->iOrder = i;
        if (hi->mask & 0x200) hi->state = c->state;
        *res = 1; return true; }
    case 0x1204: case 0x120C: {              /* SETITEM A/W */
        int i = (int)wp; HDITEM_ *hi = (HDITEM_ *)lp; if (!hi || i < 0 || i >= t->n) { *res = 0; return true; }
        hdcol_t *c = &t->col[i];
        if (hi->mask & 1) { int nw = hi->cxy; if (nw < 1) nw = 1; c->width = nw; }
        if (hi->mask & 2) cc_text_in(w, hi->pszText, m == 0x120C, c->text, sizeof c->text);
        if (hi->mask & 4) c->fmt = hi->fmt;
        if (hi->mask & 8) c->lparam = hi->lParam;
        if (hi->mask & 0x20) c->image = hi->iImage;
        if (hi->mask & 0x200) c->state = hi->state;
        draw_control(w); *res = 1; return true; }
    case 0x1205: { HDLAYOUT_ *lo = (HDLAYOUT_ *)lp; if (!lo || !lo->prc || !lo->pwpos) { *res = 0; return true; }
        int x = lo->prc->l, y = lo->prc->t, w1 = lo->prc->r - lo->prc->l; int hh = hdr_h(w);
        WINPOS32 *p = (WINPOS32 *)lo->pwpos; memset(p, 0, sizeof *p); p->x = x; p->y = y; p->cx = w1; p->cy = hh;
        lo->prc->t += hh; *res = 1; return true; }   /* HDM_LAYOUT */
    case 0x1206: { HDHITTEST_ *ht = (HDHITTEST_ *)lp; if (!ht) { *res = -1; return true; }
        int div; int i = hdr_hit(w, ht->x, &div); ht->iItem = i; ht->flags = i < 0 ? 1 : (div >= 0 ? 4 : 2); *res = i; return true; }   /* HDM_HITTEST */
    case 0x1207: { int i = (int)wp; RECT32 *r = (RECT32 *)lp; if (!r || i < 0 || i >= t->n) { *res = 0; return true; }
        r->l = hdr_x(t, i); r->r = r->l + t->col[i].width; r->t = 0; r->b = w->h; *res = 1; return true; }   /* HDM_GETITEMRECT */
    case 0x1208: { HANDLE o = t->il; t->il = lp; draw_control(w); *res = o; return true; }   /* SETIMAGELIST */
    case 0x1209: *res = t->il; return true;
    case 0x120F: *res = wp < (WPARAM)t->n ? wp : 0; return true;   /* ORDERTOINDEX */
    case 0x1210: { int *a = (int *)lp; if (a) for (int i = 0; i < t->n; i++) a[i] = i; *res = 1; return true; }   /* GETORDERARRAY */
    case 0x1211: { int *a = (int *)lp; if (a) { hdcol_t cp[32]; for (int i = 0; i < t->n; i++) if (a[i] >= 0 && a[i] < t->n) cp[i] = t->col[a[i]]; for (int i = 0; i < t->n; i++) t->col[i] = cp[i]; draw_control(w); } *res = 1; return true; }   /* SETORDERARRAY */
    case 0x1214: *res = 6; return true;      /* GETBITMAPMARGIN */
    case 0x1213: *res = 1; return true;      /* SETBITMAPMARGIN */
    case WM_SIZE: draw_control(w); *res = 0; return true;
    }
    return false;
}
static bool header_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    hdr_t *t = HDR(w);
    if (type == ME_LEAVE) { if (t->hot >= 0) { t->hot = -1; draw_control(w); } return true; }
    if (type == ME_MOVE && t->drag >= 0) {
        int nw = MAX(8, t->drag_w + (lx - t->drag_x)); if (nw != t->col[t->drag].width) { t->col[t->drag].width = nw; draw_control(w); }
        return true;
    }
    if (type == ME_DOWN) {
        int div; int i = hdr_hit(w, lx, &div);
        if (div >= 0 && (btn & MB_LEFT)) { t->drag = div; t->drag_x = lx; t->drag_w = t->col[div].width; return true; }
        if (i >= 0 && (btn & MB_LEFT)) { t->pressed = i; t->hot = i; draw_control(w); }
        return true;
    }
    if (type == ME_UP && t->drag >= 0) {
        int idx = t->drag; t->drag = -1;
        NMHEADER_ nm; memset(&nm, 0, sizeof nm); nm.iItem = idx;
        notify_parent_sz(w, w->unicode ? -327 : -307, (NMHDR32 *)&nm, sizeof nm);       /* HDN_ENDTRACK */
        return true;
    }
    if (type == ME_UP && t->pressed >= 0) {
        int i = t->pressed; t->pressed = -1; int div; int hit = hdr_hit(w, lx, &div);
        draw_control(w);
        if (hit == i) {
            int code = w->unicode ? -322 : -302;                                 /* HDN_ITEMCLICK */
            NMHEADER_ nm; memset(&nm, 0, sizeof nm); nm.iItem = i; nm.iButton = 0;
            notify_parent_sz(w, code, (NMHDR32 *)&nm, sizeof nm);
        }
        return true;
    }
    if (type == ME_DBLCLICK) {
        int div; int i = hdr_hit(w, lx, &div);
        if (div >= 0) { int code = w->unicode ? -325 : -305; notify_parent_sz(w, code, (NMHDR32 *)&div, 0); }   /* HDN_DIVIDERDBLCLICK */
        else if (i >= 0) {
            NMHEADER_ nm; memset(&nm, 0, sizeof nm); nm.iItem = i;
            notify_parent_sz(w, w->unicode ? -323 : -303, (NMHDR32 *)&nm, sizeof nm);   /* HDN_ITEMDBLCLICK */
        }
        return true;
    }
    return true;
}

/* ================================================================ month calendar */
typedef struct { int year, month, sel_y, sel_m, sel_d; CC_SYSTIME today; int first_dow; uint32_t colors[6]; bool col_set[6]; int delta; w32win_t *popup_dt; } mc_t;
static mc_t *MC(w32win_t *w) {
    if (!w->cc) {
        mc_t *m = kzalloc(sizeof *m); cc_now(&m->today);
        m->year = m->sel_y = m->today.wYear; m->month = m->sel_m = m->today.wMonth; m->sel_d = m->today.wDay; m->delta = 1; w->cc = m;
    }
    return w->cc;
}
static uint32_t mc_color(mc_t *m, int idx, uint32_t def) { return (idx >= 0 && idx < 6 && m->col_set[idx]) ? m->colors[idx] : def; }
static void mc_geom(w32win_t *w, int *title_h, int *week_h, int *cw, int *ch) {
    int f = ctl_font(w), fh = font_height(f);
    *title_h = fh + 10; *week_h = fh + 4;
    int gw = MAX(7, w->w - 8), gh = MAX(6, w->h - 4 - *title_h - *week_h);
    *cw = MAX(10, gw / 7); *ch = MAX(10, gh / 6);
}
static void mc_cell_date(mc_t *m, int row, int col, int *y, int *mo, int *d) {
    int first = cc_dow(m->year, m->month, 1), off = (first - m->first_dow + 7) % 7;
    int idx = row * 7 + col - off + 1;
    int dim = cc_dim(m->year, m->month), yy = m->year, mm = m->month;
    if (idx < 1) { int pm = mm - 1, py = yy; if (pm < 1) { pm = 12; py--; } int pdim = cc_dim(py, pm); *y = py; *mo = pm; *d = pdim + idx; }
    else if (idx > dim) { int nm = mm + 1, ny = yy; if (nm > 12) { nm = 1; ny++; } *y = ny; *mo = nm; *d = idx - dim; }
    else { *y = yy; *mo = mm; *d = idx; }
}
static void draw_monthcal(w32win_t *w, canvas_t *s, rect_t r, int f) {
    mc_t *m = MC(w); int title_h, week_h, cw, ch; mc_geom(w, &title_h, &week_h, &cw, &ch);
    uint32_t bk = mc_color(m, 4, T.window_bg), fg = mc_color(m, 1, T.text), tbk = mc_color(m, 2, T.face), tfg = mc_color(m, 3, T.text), trail = mc_color(m, 5, T.gray_text);
    draw_sunken_box(s, r, bk);
    fill_rect(s, r.x + 2, r.y + 2, r.w - 4, title_h, tbk);
    char hdr[64]; snprintf(hdr, sizeof hdr, "%s %d", cc_months[m->month - 1], m->year);
    int tw = text_width(f, hdr);
    draw_text(s, f, r.x + (r.w - tw) / 2, r.y + 2 + (title_h - font_height(f)) / 2, hdr, tfg);
    draw_text(s, f, r.x + 6, r.y + 2 + (title_h - font_height(f)) / 2, "<", tfg);
    draw_text(s, f, r.x + r.w - 16, r.y + 2 + (title_h - font_height(f)) / 2, ">", tfg);
    int y = r.y + 2 + title_h;
    int gx = r.x + (r.w - cw * 7) / 2;
    for (int c = 0; c < 7; c++) {
        int dow = (m->first_dow + c) % 7;
        const char *dn = (w->style & 0x80) ? cc_dows_2[dow] : cc_dows_short[dow];
        int dw = text_width(f, dn);
        draw_text(s, f, gx + c * cw + (cw - dw) / 2, y + 1, dn, trail);
    }
    y += week_h;
    for (int row = 0; row < 6; row++) for (int col = 0; col < 7; col++) {
        int yy, mm, dd; mc_cell_date(m, row, col, &yy, &mm, &dd);
        int cx = gx + col * cw, cy = y + row * ch;
        bool cur = yy == m->year && mm == m->month;
        bool sel = yy == m->sel_y && mm == m->sel_m && dd == m->sel_d;
        bool today = yy == m->today.wYear && mm == m->today.wMonth && dd == m->today.wDay;
        if (sel) fill_rect(s, cx + 1, cy + 1, cw - 2, ch - 2, T.select);
        if (today && !(w->style & 0x8)) { draw_rect(s, cx + 2, cy + 2, cw - 4, ch - 4, sel ? T.select_text : fg); }
        char num[8]; snprintf(num, sizeof num, "%d", dd); int nw = text_width(f, num);
        uint32_t col = sel ? T.select_text : (cur ? fg : trail);
        draw_text(s, f, cx + (cw - nw) / 2, cy + (ch - font_height(f)) / 2, num, col);
    }
}
static int mc_hit(w32win_t *w, int lx, int ly, int *kind, int *yy, int *mm, int *dd) {
    mc_t *m = MC(w); int title_h, week_h, cw, ch; mc_geom(w, &title_h, &week_h, &cw, &ch);
    if (kind) *kind = 0;
    if (lx < 2 || ly < 2 || lx >= w->w - 2 || ly >= w->h - 2) return 0;
    if (ly < 2 + title_h) {
        if (lx >= w->w - 21) { if (kind) *kind = 2; return 0; }       /* next */
        if (lx < 21) { if (kind) *kind = 1; return 0; }               /* prev */
        if (kind) *kind = 3; return 0;
    }
    int gx = (w->w - cw * 7) / 2, gy = 2 + title_h + week_h;
    if (lx < gx || ly < gy) return 0;
    int col = (lx - gx) / cw, row = (ly - gy) / ch;
    if (col < 0 || col > 6 || row < 0 || row > 5) return 0;
    mc_cell_date(m, row, col, yy, mm, dd);
    if (kind) *kind = 4;
    return 1;
}
static void mc_notify(w32win_t *w, int code) {
    mc_t *m = MC(w);
    struct { NMHDR32 h; CC_SYSTIME start, end; } nm; memset(&nm, 0, sizeof nm);
    nm.start.wYear = (WORD)m->sel_y; nm.start.wMonth = (WORD)m->sel_m; nm.start.wDay = (WORD)m->sel_d; nm.start.wDayOfWeek = (WORD)cc_dow(m->sel_y, m->sel_m, m->sel_d);
    nm.end = nm.start;
    notify_parent_sz(w, code, &nm.h, sizeof nm);
}
static bool monthcal_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    mc_t *mc = MC(w);
    switch (m) {
    case 0x1001: { if (wp == 0 && lp) { CC_SYSTIME *st = (CC_SYSTIME *)lp; memset(st, 0, sizeof *st); st->wYear = (WORD)mc->sel_y; st->wMonth = (WORD)mc->sel_m; st->wDay = (WORD)mc->sel_d; st->wDayOfWeek = (WORD)cc_dow(mc->sel_y, mc->sel_m, mc->sel_d); } *res = 1; return true; }   /* GETCURSEL */
    case 0x1002: { if (wp == 0 && lp) { CC_SYSTIME *st = (CC_SYSTIME *)lp; mc->sel_y = st->wYear; mc->sel_m = st->wMonth; mc->sel_d = st->wDay; CC_SYSTIME chk = *st; cc_norm_date(&chk); mc->sel_y = chk.wYear; mc->sel_m = chk.wMonth; mc->sel_d = chk.wDay; mc->year = mc->sel_y; mc->month = mc->sel_m; draw_control(w); } *res = 1; return true; }   /* SETCURSEL */
    case 0x1003: *res = 1; return true;      /* GETMAXSELCOUNT */
    case 0x1004: *res = 0; return true;      /* SETMAXSELCOUNT */
    case 0x1005: { CC_SYSTIME *st = (CC_SYSTIME *)lp; if (st) { memset(st, 0, 2 * sizeof *st); st[0].wYear = st[1].wYear = (WORD)mc->sel_y; st[0].wMonth = st[1].wMonth = (WORD)mc->sel_m; st[0].wDay = st[1].wDay = (WORD)mc->sel_d; } *res = 1; return true; }   /* GETSELRANGE */
    case 0x1006: { CC_SYSTIME *st = (CC_SYSTIME *)lp; if (st) { mc->sel_y = st[0].wYear; mc->sel_m = st[0].wMonth; mc->sel_d = st[0].wDay; mc->year = mc->sel_y; mc->month = mc->sel_m; draw_control(w); } *res = 1; return true; }   /* SETSELRANGE */
    case 0x1007: { CC_SYSTIME *st = (CC_SYSTIME *)lp; if (st) { memset(st, 0, 2 * sizeof *st); st[0].wYear = (WORD)mc->year; st[0].wMonth = (WORD)mc->month; st[0].wDay = 1; st[1] = st[0]; st[1].wDay = (WORD)cc_dim(st[1].wYear, st[1].wMonth); } *res = 1; return true; }   /* GETMONTHRANGE */
    case 0x1009: { RECT32 *r = (RECT32 *)lp; int f = ctl_font(w); if (r) { r->l = r->t = 0; r->r = text_width(f, "September 2026") + 56; r->b = font_height(f) + 10 + font_height(f) + 4 + 6 * (font_height(f) + 4) + 6; } *res = 1; return true; }   /* GETMINREQRECT */
    case 0x100A: { int idx = (int)wp; if (idx >= 0 && idx < 6) { mc->col_set[idx] = true; mc->colors[idx] = cref((COLORREF)lp); draw_control(w); } *res = lp; return true; }   /* SETCOLOR */
    case 0x100B: { int idx = (int)wp; if (idx >= 0 && idx < 6) { uint32_t def[6] = { T.window_bg, T.text, T.face, T.text, T.window_bg, T.gray_text }; uint32_t c0 = mc_color(mc, idx, def[idx]); *res = (LRESULT)((c0 >> 16 & 0xFF) | (c0 & 0xFF00) | ((c0 & 0xFF) << 16)); } else *res = 0; return true; }   /* GETCOLOR */
    case 0x100C: if (lp) { CC_SYSTIME *st = (CC_SYSTIME *)lp; memset(st, 0, sizeof *st); mc->today = *st; draw_control(w); } *res = 1; return true;   /* SETTODAY */
    case 0x100D: if (lp) { *(CC_SYSTIME *)lp = mc->today; } *res = 1; return true;   /* GETTODAY */
    case 0x100E: { struct { UINT cbSize; LONG x, y; UINT hit; CC_SYSTIME st; RECT32 rc; int off, row, col; } *ht = (void *)lp; if (!ht) { *res = 0; return true; }
        int yy, mm, dd, kind; bool in = mc_hit(w, ht->x, ht->y, &kind, &yy, &mm, &dd);
        if (in) { ht->hit = 0x20000 | 1; ht->st.wYear = (WORD)yy; ht->st.wMonth = (WORD)mm; ht->st.wDay = (WORD)dd; ht->st.wDayOfWeek = (WORD)cc_dow(yy, mm, dd); }
        else if (kind == 1) ht->hit = 0x10000 | 0x02000000 | 3; else if (kind == 2) ht->hit = 0x10000 | 0x01000000 | 3; else ht->hit = 0;
        *res = in ? 0x20001 : 0; return true; }   /* HITTEST */
    case 0x100F: { int o = mc->first_dow; if ((int)wp >= 0 && (int)wp <= 6) mc->first_dow = (int)wp; else if ((int)lp >= 0 && (int)lp <= 6) mc->first_dow = (int)lp; draw_control(w); *res = o; return true; }   /* SETFIRSTDAYOFWEEK */
    case 0x1010: *res = mc->first_dow; return true;
    case 0x1011: *res = 0; return true;      /* GETRANGE */
    case 0x1012: *res = 0; return true;      /* SETRANGE */
    case 0x1013: *res = mc->delta; return true;
    case 0x1014: if ((int)wp > 0) mc->delta = MIN((int)wp, 12); return true;
    case 0x1015: *res = text_width(ctl_font(w), "Today"); return true;
    case 0x1016: *res = 0; return true;      /* GETCURRENTVIEW */
    case 0x1017: *res = 1; return true;      /* GETCALENDARCOUNT */
    case 0x2005: { int o = w->unicode; w->unicode = wp != 0; *res = o; return true; }
    case 0x2006: *res = w->unicode; return true;
    }
    return false;
}
static bool monthcal_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    if (type != ME_DOWN && type != ME_DBLCLICK && type != ME_WHEEL) return true;
    mc_t *m = MC(w);
    if (type == ME_WHEEL) { if (btn > 0) { if (m->month <= 1) { m->month = 12; m->year--; } else m->month--; } else { if (m->month >= 12) { m->month = 1; m->year++; } else m->month++; } draw_control(w); return true; }
    int kind, yy, mm, dd; bool in = mc_hit(w, lx, ly, &kind, &yy, &mm, &dd);
    if (!in) {
        if (kind == 1) { if (m->month <= 1) { m->month = 12; m->year--; } else m->month--; }
        else if (kind == 2) { if (m->month >= 12) { m->month = 1; m->year++; } else m->month++; }
        if (kind == 1 || kind == 2) { draw_control(w); }
        return true;
    }
    bool changed = m->sel_y != yy || m->sel_m != mm || m->sel_d != dd;
    m->sel_y = yy; m->sel_m = mm; m->sel_d = dd; m->year = yy; m->month = mm;
    draw_control(w);
    if (m->popup_dt) {
        w32win_t *dt = m->popup_dt; extern void dt_apply_popup(w32win_t *dt, int y, int mo, int d); dt_apply_popup(dt, yy, mm, dd);
        m->popup_dt = NULL;
        if (w->top) { w->top->flags |= WF_HIDDEN; wm_need_redraw = true; }
        w->visible = false;
        return true;
    }
    if (changed) { mc_notify(w, -749); mc_notify(w, -746); } else mc_notify(w, -746);
    return true;
}

/* ================================================================ date and time picker */
typedef struct {
    CC_SYSTIME st, min, max; bool has_min, has_max;
    char fmt[64]; int field, nseg;
    char seg_kind[16]; int seg_x[16], seg_w[16];
    bool drop_open; HWND cal; int typed_val; uint32_t typed_tick;
} dt_t;
static dt_t *DT(w32win_t *w) {
    if (!w->cc) {
        dt_t *d = kzalloc(sizeof *d); cc_now(&d->st); d->st.wHour = 0; d->st.wMinute = 0; d->st.wSecond = 0; d->st.wMilliseconds = 0; cc_norm_date(&d->st);
        strlcpy(d->fmt, "yyyy-MM-dd", sizeof d->fmt); w->cc = d;
    }
    return w->cc;
}
static int dt_max_for(char kind, CC_SYSTIME *st) {
    switch (kind) { case 'y': return 9999; case 'M': return 12; case 'd': return cc_dim(st->wYear, st->wMonth); case 'H': case 'h': return 23; case 'm': case 's': return 59; }
    return 0;
}
static void dt_fmt_piece(char *out, int cap, const char *fmt, CC_SYSTIME *st, char *kind, int *adv, int font) {
    (void)font; *kind = 0; *adv = 1;
    if (!strncmp(fmt, "yyyy", 4)) { snprintf(out, cap, "%04d", st->wYear); *kind = 'y'; *adv = 4; }
    else if (!strncmp(fmt, "yy", 2)) { snprintf(out, cap, "%02d", st->wYear % 100); *kind = 'y'; *adv = 2; }
    else if (!strncmp(fmt, "MMMM", 4)) { snprintf(out, cap, "%s", cc_months[(st->wMonth - 1) % 12]); *kind = 'M'; *adv = 4; }
    else if (!strncmp(fmt, "MMM", 3)) { snprintf(out, cap, "%s", cc_months_short[(st->wMonth - 1) % 12]); *kind = 'M'; *adv = 3; }
    else if (!strncmp(fmt, "MM", 2)) { snprintf(out, cap, "%02d", st->wMonth); *kind = 'M'; *adv = 2; }
    else if (*fmt == 'M') { snprintf(out, cap, "%d", st->wMonth); *kind = 'M'; *adv = 1; }
    else if (!strncmp(fmt, "dddd", 4)) { snprintf(out, cap, "%s", cc_dows[cc_dow(st->wYear, st->wMonth, st->wDay) % 7]); *kind = 'd'; *adv = 4; }
    else if (!strncmp(fmt, "ddd", 3)) { snprintf(out, cap, "%s", cc_dows_short[cc_dow(st->wYear, st->wMonth, st->wDay) % 7]); *kind = 'd'; *adv = 3; }
    else if (!strncmp(fmt, "dd", 2)) { snprintf(out, cap, "%02d", st->wDay); *kind = 'd'; *adv = 2; }
    else if (*fmt == 'd') { snprintf(out, cap, "%d", st->wDay); *kind = 'd'; *adv = 1; }
    else if (!strncmp(fmt, "HH", 2)) { snprintf(out, cap, "%02d", st->wHour); *kind = 'H'; *adv = 2; }
    else if (*fmt == 'H') { snprintf(out, cap, "%d", st->wHour); *kind = 'H'; *adv = 1; }
    else if (!strncmp(fmt, "hh", 2)) { int h = st->wHour % 12; if (!h) h = 12; snprintf(out, cap, "%02d", h); *kind = 'h'; *adv = 2; }
    else if (*fmt == 'h') { int h = st->wHour % 12; if (!h) h = 12; snprintf(out, cap, "%d", h); *kind = 'h'; *adv = 1; }
    else if (!strncmp(fmt, "mm", 2)) { snprintf(out, cap, "%02d", st->wMinute); *kind = 'm'; *adv = 2; }
    else if (*fmt == 'm') { snprintf(out, cap, "%d", st->wMinute); *kind = 'm'; *adv = 1; }
    else if (!strncmp(fmt, "ss", 2)) { snprintf(out, cap, "%02d", st->wSecond); *kind = 's'; *adv = 2; }
    else if (*fmt == 's') { snprintf(out, cap, "%d", st->wSecond); *kind = 's'; *adv = 1; }
    else if (!strncmp(fmt, "tt", 2)) { snprintf(out, cap, "%s", st->wHour < 12 ? "AM" : "PM"); *adv = 2; }
    else if (*fmt == 't') { snprintf(out, cap, "%s", st->wHour < 12 ? "A" : "P"); *adv = 1; }
    else if (*fmt == '\'') {
        int n = 0; fmt++; while (fmt[n] && fmt[n] != '\'' && n < cap - 1) { out[n] = fmt[n]; n++; }
        out[n] = 0; *adv = n + (fmt[n] == '\'' ? 2 : 1); return;
    } else { out[0] = *fmt; out[1] = 0; *adv = 1; return; }
}
static void dt_build(w32win_t *w, dt_t *d, char *buf, int cap, int *out_w) {
    int font = ctl_font(w), x = 0, pos = 0; const char *f = d->fmt;
    d->nseg = 0;
    while (*f && pos < cap - 8) {
        char piece[64], sk; int nx = 0;
        dt_fmt_piece(piece, sizeof piece, f, &d->st, &sk, &nx, font);
        int plen = (int)strlen(piece);
        if (plen <= 0) break;
        int adv = nx ? nx : 1;
        if (sk && d->nseg < 16) {
            d->seg_kind[d->nseg] = sk; d->seg_x[d->nseg] = x; d->seg_w[d->nseg] = text_width(font, piece); d->nseg++;
        }
        int cp = MIN(plen, cap - pos - 1); memcpy(buf + pos, piece, (size_t)cp); pos += cp; x += text_width(font, piece);
        f += adv;
    }
    buf[pos] = 0;
    if (d->nseg == 0) { d->seg_kind[0] = 0; d->seg_x[0] = 0; d->seg_w[0] = 0; d->nseg = 0; }
    if (d->field >= d->nseg) d->field = MAX(0, d->nseg - 1);
    if (out_w) *out_w = x;
}
static void dt_notify(w32win_t *w) {
    dt_t *d = DT(w);
    struct { NMHDR32 h; UINT flags; CC_SYSTIME st; } nm; memset(&nm, 0, sizeof nm);
    nm.st = d->st; notify_parent_sz(w, -759, &nm.h, sizeof nm);   /* DTN_DATETIMECHANGE */
}
static void dt_clamp(w32win_t *w) {
    dt_t *d = DT(w); cc_norm_date(&d->st);
    if (d->has_min && cc_cmp_date(&d->st, &d->min) < 0) d->st = d->min;
    if (d->has_max && cc_cmp_date(&d->st, &d->max) > 0) d->st = d->max;
    cc_norm_date(&d->st);
}
static void dt_adjust(w32win_t *w, int field, int delta) {
    dt_t *d = DT(w); if (field < 0 || field >= d->nseg) return; char kind = d->seg_kind[field];
    if (delta >= 0) { /* fallthrough */ }
    switch (kind) {
    case 'y': d->st.wYear = (WORD)CLAMP((int)d->st.wYear + delta, 1, 9999); break;
    case 'M': cc_add_month(&d->st, delta); break;
    case 'd': cc_add_day(&d->st, delta); break;
    case 'H': case 'h': d->st.wHour = (WORD)(((int)d->st.wHour + delta) % 24); if ((int)d->st.wHour < 0) d->st.wHour += 24; break;
    case 'm': d->st.wMinute = (WORD)(((int)d->st.wMinute + delta) % 60); if ((int)d->st.wMinute < 0) d->st.wMinute += 60; break;
    case 's': d->st.wSecond = (WORD)(((int)d->st.wSecond + delta) % 60); if ((int)d->st.wSecond < 0) d->st.wSecond += 60; break;
    }
    dt_clamp(w); draw_control(w); dt_notify(w);
}
static void dt_set_typed(w32win_t *w, dt_t *d, int digit) {
    if (d->field < 0 || d->field >= d->nseg) return; char kind = d->seg_kind[d->field];
    uint32_t now = timer_ticks();
    if (now - d->typed_tick > 1000) d->typed_val = 0;
    d->typed_tick = now;
    int maxdig = kind == 'y' ? 4 : 2;
    if (d->typed_val >= (maxdig == 4 ? 1000 : 10) && kind != 'y') d->typed_val = digit; else d->typed_val = d->typed_val * 10 + digit;
    int mv = dt_max_for(kind, &d->st);
    int lo = (kind == 'y') ? 1 : 0;
    if (d->typed_val > mv) d->typed_val = digit;
    if (d->typed_val < lo) d->typed_val = lo;
    switch (kind) {
    case 'y': d->st.wYear = (WORD)d->typed_val; break;
    case 'M': d->st.wMonth = (WORD)d->typed_val; break;
    case 'd': d->st.wDay = (WORD)d->typed_val; break;
    case 'H': case 'h': d->st.wHour = (WORD)d->typed_val; break;
    case 'm': d->st.wMinute = (WORD)d->typed_val; break;
    case 's': d->st.wSecond = (WORD)d->typed_val; break;
    }
    dt_clamp(w); draw_control(w); dt_notify(w);
}
void dt_apply_popup(w32win_t *w, int y, int mo, int d) {
    if (!w || w->ctl != CTL_DATETIME) return;
    dt_t *dt = DT(w); dt->st.wYear = (WORD)y; dt->st.wMonth = (WORD)mo; dt->st.wDay = (WORD)d; dt->drop_open = false; dt->cal = 0;
    dt_clamp(w); draw_control(w); dt_notify(w);
}
static void dt_open_calendar(w32win_t *w) {
    dt_t *d = DT(w); if (d->drop_open && d->cal && W((uintptr_t)d->cal)) return;
    w32win_t *tp = top_of(w); if (!tp || !tp->top) return;
    rect_t cr = wm_client_rect(tp->top); int ox, oy; abs_origin(w, &ox, &oy);
    int sx = cr.x + ox, sy = cr.y + oy + w->h;
    HWND hc = CreateWindowExA(0, "SysMonthCal32", "", 0x80000000u | WS_BORDER, sx, sy, 230, 184, NULL, 0, w->proc->base, NULL);
    w32win_t *c = W(hc); if (!c) return;
    mc_t *m = MC(c); m->year = m->sel_y = d->st.wYear; m->month = m->sel_m = d->st.wMonth; m->sel_d = d->st.wDay;
    m->popup_dt = w; c->owner_hwnd = (uintptr_t)w; c->top->owner = tp->top;
    c->visible = true; c->top->x = sx; c->top->y = sy; wm_resize_client(c->top, 230, 184); c->top->flags &= ~WF_HIDDEN;
    d->cal = hc; d->drop_open = true; wm_need_redraw = true; draw_control(c);
    NMHDR32 nm; notify_parent_sz(w, -754, &nm, sizeof nm);   /* DTN_DROPDOWN */
}
static void dt_close_calendar(w32win_t *w) {
    dt_t *d = DT(w); if (!d->drop_open) return;
    w32win_t *c = W((uintptr_t)d->cal); if (c) { if (c->top) { c->top->flags |= WF_HIDDEN; wm_need_redraw = true; } c->visible = false; mc_t *m = MC(c); m->popup_dt = NULL; }
    d->drop_open = false; d->cal = 0; NMHDR32 nm; notify_parent_sz(w, -753, &nm, sizeof nm);   /* DTN_CLOSEUP */
}
static void draw_datetime(w32win_t *w, canvas_t *s, rect_t r, int f) {
    dt_t *d = DT(w); bool updn = (w->style & 1) != 0;
    draw_sunken_box(s, r, w->enabled ? T.window_bg : T.face);
    int bw = updn ? 17 : 17;
    rect_t in = R(r.x + 3, r.y + 2, r.w - bw - 5, r.h - 4);
    rect_t old = canvas_push_clip(s, in);
    char buf[256]; dt_build(w, d, buf, sizeof buf, NULL);
    int ty = r.y + (r.h - font_height(f)) / 2;
    if (d->nseg > 0 && focus_win == w) {
        int fi = CLAMP(d->field, 0, d->nseg - 1);
        rect_t sr = R(r.x + 3 + d->seg_x[fi] - 1, r.y + 3, d->seg_w[fi] + 2, r.h - 6);
        if (sr.x < in.x + in.w) fill_rect(s, sr.x, sr.y, MIN(sr.w, in.x + in.w - sr.x), sr.h, T.select);
    }
    /* draw full text; selected segment may be overpainted white by a second pass over its substring */
    draw_text(s, f, r.x + 3, ty, buf, w->enabled ? T.text : T.gray_text);
    if (d->nseg > 0 && focus_win == w) {
        int fi = CLAMP(d->field, 0, d->nseg - 1);
        /* find the substring for this segment by rebuilding pieces */
        const char *fb = d->fmt; int seg = 0;
        while (*fb && seg <= fi) {
            char piece[64], sk; int nx = 0; dt_fmt_piece(piece, sizeof piece, fb, &d->st, &sk, &nx, f);
            int plen = (int)strlen(piece); if (plen <= 0) break;
            if (sk) { if (seg == fi) { int sx = r.x + 3 + d->seg_x[fi]; rect_t o2 = canvas_push_clip(s, R(sx - 1, r.y + 2, d->seg_w[fi] + 2, r.h - 4)); fill_rect(s, sx - 1, r.y + 3, d->seg_w[fi] + 2, r.h - 6, T.select); draw_text(s, f, sx, ty, piece, T.select_text); s->clip = o2; break; } seg++; }
            fb += nx ? nx : 1;
        }
    }
    s->clip = old;
    if (updn) {
        int h1 = r.h / 2;
        rect_t b = R(r.x + r.w - bw - 1, r.y + 1, bw, h1);
        bevel_deep(s, b.x, b.y, b.w, b.h, true); int cx = b.x + b.w / 2, cy = b.y + b.h / 2;
        for (int k = 0; k < 3; k++) hline(s, cx - k, cy + 1 - k, 2 * k + 1, T.text);
        b.y += h1; b.h = r.h - 2 - h1; bevel_deep(s, b.x, b.y, b.w, b.h, true); cy = b.y + b.h / 2;
        for (int k = 0; k < 3; k++) hline(s, cx - k, cy - 1 + k, 2 * k + 1, T.text);
    } else {
        rect_t b = R(r.x + r.w - bw - 2, r.y + 2, bw, r.h - 4);
        draw_button(s, b, "", w->hot, w->pressed, false, w->enabled);
        draw_arrow(s, b.x + b.w / 2, b.y + b.h / 2, 1, w->enabled ? T.text : T.gray_text);
    }
    if (focus_win == w) dotted_rect(s, r.x + 1, r.y + 1, r.w - 2, r.h - 2, T.text);
    (void)ty;
}
static int dt_seg_at(w32win_t *w, int lx) {
    dt_t *d = DT(w); int x = lx - 3;
    for (int i = 0; i < d->nseg; i++) if (x >= d->seg_x[i] && x < d->seg_x[i] + d->seg_w[i] + 2) return i;
    return d->nseg ? (x < d->seg_x[0] ? 0 : d->nseg - 1) : -1;
}
static bool datetime_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    dt_t *d = DT(w);
    switch (m) {
    case 0x1001: if (lp) *(CC_SYSTIME *)lp = d->st; *res = 0; return true;   /* GETSYSTEMTIME */
    case 0x1002: if (wp == 0 && lp) { d->st = *(CC_SYSTIME *)lp; dt_clamp(w); draw_control(w); dt_notify(w); } *res = 0; return true;   /* SETSYSTEMTIME */
    case 0x1003: { CC_SYSTIME *st = (CC_SYSTIME *)lp; if (st) { memset(st, 0, 2 * sizeof *st); if (wp & 1 && d->has_min) st[0] = d->min; if (wp & 2 && d->has_max) st[1] = d->max; } *res = 1; return true; }   /* GETRANGE */
    case 0x1004: { CC_SYSTIME *st = (CC_SYSTIME *)lp; if (st) { if (wp & 1) { d->min = st[0]; d->has_min = true; } if (wp & 2) { d->max = st[1]; d->has_max = true; } } *res = 1; return true; }   /* SETRANGE */
    case 0x1005: case 0x1032: { if (lp) { char tmp[64]; if (m == 0x1032) w2u((const WCHAR *)lp, tmp, sizeof tmp); else strlcpy(tmp, (const char *)lp, sizeof tmp); if (tmp[0]) strlcpy(d->fmt, tmp, sizeof d->fmt); draw_control(w); } *res = 1; return true; }   /* SETFORMAT */
    case 0x1006: *res = 0; return true;      /* SETMCCOLOR */
    case 0x1007: *res = 0; return true;      /* GETMCCOLOR */
    case 0x1008: *res = (LRESULT)d->cal; return true;
    case 0x1009: *res = (LRESULT)w->font; return true;
    case 0x100A: *res = (LRESULT)w->font; return true;
    case 0x100B: *res = (LRESULT)w->style; return true;
    case 0x1013: dt_close_calendar(w); *res = 0; return true;   /* CLOSEMONTHCAL */
    case 0x1014: *res = 0; return true;      /* GETDATETIMEPICKERINFO */
    case 0x100F: { int *sz = (int *)lp; char buf[256]; int tw; dt_build(w, d, buf, sizeof buf, &tw); if (sz) { sz[0] = tw + 28; sz[1] = font_height(ctl_font(w)) + 8; } *res = 1; return true; }   /* GETIDEALSIZE */
    }
    return false;
}
static bool datetime_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    dt_t *d = DT(w); (void)ly;
    if (type == ME_LEAVE) { if (w->hot) { w->hot = false; draw_control(w); } return true; }
    if (type == ME_DOWN && (btn & MB_LEFT)) {
        set_focus_ctl(w);
        if (lx >= w->w - 20) {
            if (w->style & 1) { dt_adjust(w, d->field, ly < w->h / 2 ? 1 : -1); }
            else dt_open_calendar(w);
            return true;
        }
        int f = dt_seg_at(w, lx); if (f >= 0) d->field = f; d->typed_val = 0; draw_control(w);
        return true;
    }
    if (type == ME_DBLCLICK && lx < w->w - 20) { int f = dt_seg_at(w, lx); if (f >= 0) d->field = f; if (w->style & 1) dt_adjust(w, d->field, 1); else dt_open_calendar(w); return true; }
    return true;
}
static bool datetime_key(w32win_t *w, key_event_t *e) {
    dt_t *d = DT(w); if (!e->pressed) return true;
    int k = e->key;
    if (k == KEY_LEFT) { if (d->field > 0) d->field--; d->typed_val = 0; draw_control(w); return true; }
    if (k == KEY_RIGHT) { if (d->field + 1 < d->nseg) d->field++; d->typed_val = 0; draw_control(w); return true; }
    if (k == KEY_UP) { dt_adjust(w, d->field, 1); return true; }
    if (k == KEY_DOWN) { dt_adjust(w, d->field, -1); return true; }
    if (k == KEY_PGUP) { dt_adjust(w, d->field, 1); return true; }
    if (k == KEY_PGDN) { dt_adjust(w, d->field, -1); return true; }
    if (k == KEY_F4) { dt_open_calendar(w); return true; }
    if (k == KEY_ESC) { dt_close_calendar(w); return true; }
    if (k >= '0' && k <= '9') { dt_set_typed(w, d, k - '0'); return true; }
    if (k == KEY_BACKSPACE || k == KEY_DELETE) {
        if (d->field >= 0 && d->field < d->nseg) {
            char kind = d->seg_kind[d->field]; int lo = kind == 'y' ? 2000 : (kind == 'd' || kind == 'M' ? 1 : 0);
            switch (kind) { case 'y': d->st.wYear = (WORD)lo; break; case 'M': d->st.wMonth = 1; break; case 'd': d->st.wDay = 1; break; case 'H': case 'h': d->st.wHour = 0; break; case 'm': d->st.wMinute = 0; break; case 's': d->st.wSecond = 0; break; }
            dt_clamp(w); draw_control(w); dt_notify(w);
        }
        return true;
    }
    return k != KEY_TAB && k != KEY_ENTER && k != KEY_ESC;
}

/* ================================================================ IP address and hotkey controls */
typedef struct { int v[4], field, maxv[4]; } ip_t;
static ip_t *IPW(w32win_t *w) {
    if (!w->cc) { ip_t *p = kzalloc(sizeof *p); for (int i = 0; i < 4; i++) { p->v[i] = -1; p->maxv[i] = 255; } w->cc = p; }
    return w->cc;
}
static void ip_text(w32win_t *w, ip_t *p) {
    char b[32]; int o = 0;
    for (int i = 0; i < 4; i++) { if (i) b[o++] = '.'; if (p->v[i] >= 0) o += snprintf(b + o, sizeof b - o, "%d", p->v[i]); }
    b[o] = 0; strlcpy(w->text, b, sizeof w->text);
}
static void ip_draw(w32win_t *w, canvas_t *s, rect_t r, int f) {
    ip_t *p = IPW(w); draw_sunken_box(s, r, w->enabled ? T.window_bg : T.face);
    int cw = MAX(18, text_width(f, "000") + 6), dw = text_width(f, ".") + 2, tw = cw * 4 + dw * 3;
    int x = r.x + MAX(4, (r.w - tw) / 2), ty = r.y + (r.h - font_height(f)) / 2;
    for (int i = 0; i < 4; i++) {
        rect_t fr = R(x, r.y + 2, cw, r.h - 4);
        bool sel = focus_win == w && p->field == i;
        if (sel) fill_rect(s, fr.x, fr.y, fr.w, fr.h, T.select);
        char num[8]; if (p->v[i] < 0) num[0] = 0; else snprintf(num, sizeof num, "%d", p->v[i]);
        int nw = text_width(f, num);
        draw_text(s, f, x + (cw - nw) / 2, ty, num, sel ? T.select_text : (w->enabled ? T.text : T.gray_text));
        if (sel) { if (dotted_rect(s, fr.x, fr.y, fr.w, fr.h, T.text), p->v[i] < 0) { int cx = x + cw / 2; vline(s, cx, ty, font_height(f), T.select_text); } }
        x += cw;
        if (i < 3) { draw_text(s, f, x + dw / 2, ty, ".", T.text); x += dw; }
    }
    if (focus_win == w) dotted_rect(s, r.x + 1, r.y + 1, r.w - 2, r.h - 2, T.text);
    ip_text(w, p);
}
static int ip_field_at(w32win_t *w, int lx) {
    int f = ctl_font(w), cw = MAX(18, text_width(f, "000") + 6), dw = text_width(f, ".") + 2, tw = cw * 4 + dw * 3;
    int x = MAX(4, (w->w - tw) / 2);
    for (int i = 0; i < 4; i++) { if (lx >= x && lx < x + cw) return i; x += cw; if (lx >= x && lx < x + dw) return i + 1 < 4 ? i + 1 : i; x += dw; }
    return lx < x ? 0 : 3;
}
static void ip_notify(w32win_t *w, ip_t *p) {
    struct { NMHDR32 h; int iField, iValue; } nm; memset(&nm, 0, sizeof nm);
    nm.iField = p->field; nm.iValue = p->v[p->field];
    notify_parent_sz(w, -860, &nm.h, sizeof nm);   /* IPN_FIELDCHANGED */
}
static bool ip_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    ip_t *p = IPW(w);
    switch (m) {
    case 0x464: for (int i = 0; i < 4; i++) p->v[i] = -1; p->field = 0; draw_control(w); *res = 0; return true;   /* IPM_CLEARADDRESS */
    case 0x465: { uint32_t v = (uint32_t)lp; p->v[0] = (int)((v >> 24) & 255); p->v[1] = (int)((v >> 16) & 255); p->v[2] = (int)((v >> 8) & 255); p->v[3] = (int)(v & 255); draw_control(w); *res = 0; return true; }   /* SETADDRESS */
    case 0x466: { int n = 0; uint32_t v = 0; for (int i = 0; i < 4; i++) { int x = p->v[i] < 0 ? 0 : p->v[i]; if (p->v[i] >= 0) n++; v = (v << 8) | (uint32_t)(x & 255); } if (lp) *(uint32_t *)lp = v; *res = n; return true; }   /* GETADDRESS */
    case 0x467: { int f = (int)wp; if (f < 0 || f > 3) f = 3; const char *r = lp > 0x10000 ? (const char *)lp : NULL; int lo = 0, hi = 0; bool dash = false;
        if (r) { while (*r) { if (*r == '-') { dash = true; r++; continue; } if (*r < '0' || *r > '9') break; if (!dash) lo = lo * 10 + (*r - '0'); else hi = hi * 10 + (*r - '0'); r++; } } else if ((int)lp > 0 && (int)lp < 1000) { lo = (int)lp; }
        int mx = dash ? hi : lo; if (mx <= 0 || mx > 255) mx = 255; p->maxv[f] = mx; *res = 0; return true; }   /* SETRANGE */
    case 0x468: if (wp >= 0 && wp < 4) { p->field = (int)wp; draw_control(w); } *res = 0; return true;   /* SETFOCUS */
    case 0x469: { bool blank = true; for (int i = 0; i < 4; i++) if (p->v[i] >= 0) blank = false; *res = blank ? 1 : 0; return true; }   /* ISBLANK */
    case 0x46A: *res = p->field; return true;
    }
    return false;
}
static bool ip_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    ip_t *p = IPW(w); (void)ly;
    if (type == ME_DOWN && (btn & MB_LEFT)) { set_focus_ctl(w); int f = ip_field_at(w, lx); if (f != p->field) { p->field = f; } draw_control(w); return true; }
    if (type == ME_WHEEL) { p->v[p->field] = CLAMP((p->v[p->field] < 0 ? 0 : p->v[p->field]) + (btn > 0 ? 1 : -1), 0, p->maxv[p->field]); draw_control(w); ip_notify(w, p); return true; }
    return true;
}
static bool ip_key(w32win_t *w, key_event_t *e) {
    ip_t *p = IPW(w); if (!e->pressed) return true; int k = e->key;
    if (k >= '0' && k <= '9') {
        int old = p->v[p->field], nv;
        if (old < 0) nv = k - '0'; else { nv = old * 10 + (k - '0'); if (nv > p->maxv[p->field] && old > 0) nv = k - '0'; }
        if (nv > p->maxv[p->field]) nv = p->maxv[p->field];
        p->v[p->field] = nv;
        if (nv >= 100 || nv == p->maxv[p->field] || (old >= 10)) { if (p->field < 3) p->field++; }
        draw_control(w); ip_notify(w, p); return true;
    }
    if (k == KEY_BACKSPACE) {
        if (p->v[p->field] >= 10) p->v[p->field] /= 10; else if (p->v[p->field] >= 0) p->v[p->field] = -1; else if (p->field > 0) { p->field--; p->v[p->field] = -1; }
        draw_control(w); ip_notify(w, p); return true;
    }
    if (k == KEY_DELETE) { p->v[p->field] = -1; draw_control(w); ip_notify(w, p); return true; }
    if (k == KEY_LEFT) { if (p->field > 0) p->field--; draw_control(w); return true; }
    if (k == KEY_RIGHT) { if (p->field < 3) p->field++; draw_control(w); return true; }
    if (k == '.') { if (p->field < 3) p->field++; draw_control(w); return true; }
    if (k == KEY_HOME) { p->field = 0; draw_control(w); return true; }
    if (k == KEY_END) { p->field = 3; draw_control(w); return true; }
    if (k == KEY_UP || k == KEY_DOWN) { int old = p->v[p->field]; int v = old < 0 ? 0 : old; v += k == KEY_UP ? 1 : -1; if (v > p->maxv[p->field]) v = k == KEY_UP ? 0 : p->maxv[p->field]; if (v < 0) v = p->maxv[p->field]; p->v[p->field] = v; draw_control(w); ip_notify(w, p); return true; }
    if (k == KEY_TAB) return false;
    return true;
}

typedef struct { WORD vk, mods, rules; } hk_t;
static hk_t *HKW(w32win_t *w) { if (!w->cc) w->cc = kzalloc(sizeof(hk_t)); return w->cc; }
static void hk_name(const hk_t *h, char *out, int cap) {
    out[0] = 0; int o = 0;
    if (!h->vk) { strlcpy(out, "None", cap); return; }
    if (h->mods & 4) o += snprintf(out + o, cap - o, "Alt+");
    if (h->mods & 2) o += snprintf(out + o, cap - o, "Ctrl+");
    if (h->mods & 1) o += snprintf(out + o, cap - o, "Shift+");
    char key[24];
    if ((h->vk >= '0' && h->vk <= '9') || (h->vk >= 'A' && h->vk <= 'Z')) { key[0] = (char)h->vk; key[1] = 0; }
    else if (h->vk >= 0x70 && h->vk <= 0x87) snprintf(key, sizeof key, "F%d", h->vk - 0x6F);
    else switch (h->vk) { case 0x20: strcpy(key, "Space"); break; case 0x0D: strcpy(key, "Enter"); break; case 0x09: strcpy(key, "Tab"); break; case 0x1B: strcpy(key, "Esc"); break; case 0x2E: strcpy(key, "Delete"); break; case 0x08: strcpy(key, "Backspace"); break; case 0x25: strcpy(key, "Left"); break; case 0x26: strcpy(key, "Up"); break; case 0x27: strcpy(key, "Right"); break; case 0x28: strcpy(key, "Down"); break; default: snprintf(key, sizeof key, "0x%02X", h->vk); break; }
    snprintf(out + o, cap - o, "%s", key);
}
static void draw_hotkey(w32win_t *w, canvas_t *s, rect_t r, int f) {
    hk_t *h = HKW(w); draw_sunken_box(s, r, w->enabled ? T.window_bg : T.face);
    char t[64]; hk_name(h, t, sizeof t);
    rect_t old = canvas_push_clip(s, R(r.x + 2, r.y + 2, r.w - 4, r.h - 4));
    draw_text(s, f, r.x + 4, r.y + (r.h - font_height(f)) / 2, t, w->enabled ? T.text : T.gray_text);
    if (focus_win == w) vline(s, r.x + 4 + text_width(f, t), r.y + 3, r.h - 6, T.text);
    s->clip = old;
}
static bool hotkey_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    hk_t *h = HKW(w);
    switch (m) {
    case 0x401: h->vk = (WORD)(wp & 0xFF); h->mods = (WORD)((wp >> 8) & 0xFF); draw_control(w); *res = 0; return true;   /* HKM_SETHOTKEY */
    case 0x402: *res = (LRESULT)(h->vk | (h->mods << 8)); return true;   /* HKM_GETHOTKEY */
    case 0x403: h->rules = (WORD)(lp & 0xFF); *res = 0; return true;     /* HKM_SETRULES */
    }
    return false;
}
static bool hotkey_key(w32win_t *w, key_event_t *e) {
    hk_t *h = HKW(w); if (!e->pressed) return true;
    int k = e->key, vk = 0;
    if (k == KEY_BACKSPACE || k == KEY_DELETE) { h->vk = 0; h->mods = 0; draw_control(w); return true; }
    if (k == KEY_LSHIFT || k == KEY_RSHIFT || k == KEY_LCTRL || k == KEY_LALT || k == KEY_TAB || k == KEY_ESC) return true;
    if (k >= 'a' && k <= 'z') vk = k - 32; else if (k >= 'A' && k <= 'Z') vk = k; else if (k >= '0' && k <= '9') vk = k;
    else if (k >= KEY_F1 && k <= KEY_F12) vk = 0x70 + (k - KEY_F1);
    else if (k == KEY_ENTER) vk = 0x0D; else if (k == ' ') vk = 0x20;
    else if (k == KEY_LEFT) vk = 0x25; else if (k == KEY_UP) vk = 0x26; else if (k == KEY_RIGHT) vk = 0x27; else if (k == KEY_DOWN) vk = 0x28;
    else if (e->ch >= 32 && e->ch < 127) { char c = e->ch; if (c >= 'a' && c <= 'z') c -= 32; if (c != ' ') vk = (unsigned char)c; }
    if (!vk) return true;
    WORD mods = 0;
    if (keystate[0x10]) mods |= 1; if (keystate[0x11]) mods |= 2; if (keystate[0x12]) mods |= 4;
    h->vk = (WORD)vk; h->mods = mods; draw_control(w);
    notify_cmd(w, 0x300);   /* EN_CHANGE */
    return true;
}
static bool hotkey_mouse(w32win_t *w, int type, int lx, int ly, int btn) { (void)lx; (void)ly; if (type == ME_DOWN && (btn & MB_LEFT)) { set_focus_ctl(w); return true; } return true; }

/* ================================================================ syslink control */
typedef struct { int x0, x1, y0, y1, id; char url[256]; } linkrect_t;
typedef struct { linkrect_t links[8]; int nlinks; int hot; } link_t;
static link_t *LNK(w32win_t *w) { if (!w->cc) w->cc = kzalloc(sizeof(link_t)); return w->cc; }
typedef struct { UINT mask; int iLink; UINT state, stateMask; WCHAR szID[2083]; WCHAR szUrl[2084]; } LITEM_;
typedef struct { NMHDR32 hdr; LITEM_ item; } NMLINK_;
static void link_draw_run(canvas_t *s, int f, int x, int y, const char *txt, int len, uint32_t col, bool underline) {
    char tmp[512]; int n = MIN(len, 511); memcpy(tmp, txt, (size_t)n); tmp[n] = 0;
    draw_text_n(s, f, x, y, tmp, n, col);
    if (underline) { int w = text_width_n(f, tmp, n); hline(s, x, y + font_height(f) - 1, w, col); }
}
static void draw_link(w32win_t *w, canvas_t *s, rect_t r, int f) {
    link_t *l = LNK(w); l->nlinks = 0;
    if (w->style & 0x2000) { fill_rect(s, r.x, r.y, r.w, r.h, T.face); bevel_deep(s, r.x, r.y, r.w, r.h, true); }
    const char *p = w->text; int x = r.x + 4 + ((w->style & 0x20) ? 2 : 0), y = r.y + (r.h - font_height(f)) / 2;
    int fh = font_height(f); char buf[512]; int bi = 0; bool in_a = false, bold = false, under = false; char url[256] = ""; int start_x = x, id = 0;
    while (*p) {
        if (!strncasecmp(p, "<a ", 3) || !strncasecmp(p, "<a>", 3)) {
            if (bi) { link_draw_run(s, f, x, y, buf, bi, T.text, false); x += text_width_n(f, buf, bi); bi = 0; }
            p += 2; url[0] = 0; in_a = true; id++;
            while (*p && *p != '>') {
                while (*p == ' ') p++;
                if (!strncasecmp(p, "href=", 5)) { p += 5; char q = 0; if (*p == '"' || *p == '\'') q = *p++; int u = 0; while (*p && *p != q && *p != '>' && u < 255) url[u++] = *p++; url[u] = 0; }
                else while (*p && *p != '>' && *p != ' ') p++;
            }
            if (*p == '>') p++; under = true; start_x = x;
            continue;
        }
        if (!strncasecmp(p, "</a>", 4)) {
            if (bi) { link_draw_run(s, f, x, y, buf, bi, l->hot == id ? T.select_text : RGB(0, 0, 220), true); x += text_width_n(f, buf, bi); bi = 0; }
            if (l->nlinks < 8) { l->links[l->nlinks].x0 = start_x; l->links[l->nlinks].x1 = x; l->links[l->nlinks].y0 = y; l->links[l->nlinks].y1 = y + fh; l->links[l->nlinks].id = id; strlcpy(l->links[l->nlinks].url, url, 256); l->nlinks++; }
            p += 4; in_a = false; under = false; continue;
        }
        if (*p == '<') { while (*p && *p != '>') p++; if (*p) p++; continue; }
        if (bi < 511) buf[bi++] = *p; p++;
    }
    if (bi) { link_draw_run(s, f, x, y, buf, bi, in_a ? RGB(0, 0, 220) : T.text, in_a); }
    (void)bold;
}
static int link_hit(w32win_t *w, int lx, int ly) {
    link_t *l = LNK(w); for (int i = 0; i < l->nlinks; i++) if (lx >= l->links[i].x0 && lx <= l->links[i].x1 && ly >= l->links[i].y0 && ly < l->links[i].y1) return i; return -1;
}
static void link_notify(w32win_t *w, int code, int li) {
    link_t *l = LNK(w); NMLINK_ *nm = kzalloc(sizeof *nm); if (!nm) return;
    if (li >= 0 && li < l->nlinks) { nm->item.mask = 1; nm->item.iLink = li; u2w(l->links[li].url, nm->item.szUrl, 2084); }
    notify_parent_sz(w, code, &nm->hdr, sizeof *nm);
}
static bool link_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    link_t *l = LNK(w);
    if (!w->enabled) return true;
    if (type == ME_MOVE) { int h = link_hit(w, lx, ly); if (h != l->hot) { l->hot = h; draw_control(w); } return true; }
    if (type == ME_LEAVE) { if (l->hot >= 0) { l->hot = -1; draw_control(w); } return true; }
    if (type == ME_DOWN) { set_focus_ctl(w); int h = link_hit(w, lx, ly); if (h >= 0) { l->hot = h; draw_control(w); } return true; }
    if (type == ME_UP) {
        int h = link_hit(w, lx, ly);
        if (h >= 0) { link_notify(w, -2, h); if (l->links[h].url[0]) { if (!strncasecmp(l->links[h].url, "http://", 7) || !strncasecmp(l->links[h].url, "https://", 8) || !strncasecmp(l->links[h].url, "www.", 4)) shell_open(l->links[h].url, NULL); } }
        return true;
    }
    if (type == ME_DBLCLICK) { int h = link_hit(w, lx, ly); if (h >= 0) link_notify(w, -2, h); return true; }
    return true;
}

/* ================================================================ tooltip control */
typedef struct { HWND hwnd; uintptr_t id; RECT32 rect; uint32_t flags; LPARAM lparam; char text[512]; bool callback; bool present; } tt_tool_t;
typedef struct {
    tt_tool_t tool[32]; int n;
    bool enabled, visible, tracked, pending;
    int cur, hover_tool, delay_initial, delay_autopop, delay_reshow;
    uint32_t bk, fg; int maxwidth; RECT32 margin;
    int track_x, track_y;
    window_t *hover_win;
    char title[64]; int icon;
    char show_text[1024];
} tt_t;
typedef struct { UINT cbSize, uFlags; HWND hwnd; uintptr_t uId; RECT32 rect; HINSTANCE hinst; void *lpszText; LPARAM lParam; void *lpReserved; } TTTOOLINFO_;
typedef struct { NMHDR32 h; char *lpszText; char szText[80]; HINSTANCE hinst; UINT uFlags; LPARAM lParam; } NMTTDIA_;
typedef struct { NMHDR32 h; WCHAR *lpszText; WCHAR szText[80]; HINSTANCE hinst; UINT uFlags; LPARAM lParam; } NMTTDIW_;
static tt_t *TT(w32win_t *w) {
    if (!w->cc) {
        tt_t *t = kzalloc(sizeof *t); t->enabled = true; t->cur = -1; t->hover_tool = -1;
        t->delay_initial = 500; t->delay_autopop = 5000; t->delay_reshow = 100;
        t->bk = 0xFFFFFFE1u; t->fg = 0xFF000000u; t->margin.l = t->margin.t = 4; t->margin.r = t->margin.b = 4;
        w->cc = t;
    }
    return w->cc;
}
static int tt_find(tt_t *t, HWND hwnd, uintptr_t id) {
    for (int i = 0; i < t->n; i++) if (t->tool[i].present && t->tool[i].hwnd == hwnd && t->tool[i].id == id) return i;
    return -1;
}
static void tt_info_to_tool(w32win_t *w, tt_tool_t *tool, const TTTOOLINFO_ *ti, bool wide) {
    tool->hwnd = ti->hwnd; tool->id = ti->uId; tool->flags = ti->uFlags; tool->rect = ti->rect; tool->lparam = ti->lParam;
    tool->callback = false; tool->text[0] = 0;
    if (!ti->lpszText) return;
    if ((intptr_t)ti->lpszText == -1) { tool->callback = true; return; }
    if ((uintptr_t)ti->lpszText > 0x10000) {
        if (wide) w2u((const WCHAR *)ti->lpszText, tool->text, sizeof tool->text);
        else strlcpy(tool->text, (const char *)ti->lpszText, sizeof tool->text);
    }
}
static void tt_tool_to_info(w32win_t *w, const tt_tool_t *tool, TTTOOLINFO_ *ti, bool wide) {
    ti->uFlags = tool->flags; ti->hwnd = tool->hwnd; ti->uId = tool->id; ti->rect = tool->rect; ti->lParam = tool->lparam;
    if (ti->lpszText && (uintptr_t)ti->lpszText > 0x10000) {
        if (wide) u2w(tool->text, (WCHAR *)ti->lpszText, 512);
        else strlcpy((char *)ti->lpszText, tool->text, 512);
    }
}
static void tt_tool_text(w32win_t *w, tt_tool_t *tool, char *out, int cap) {
    if (!tool->callback) { strlcpy(out, tool->text, cap); return; }
    out[0] = 0;
    w32win_t *ow = W(w->owner_hwnd); if (!ow) ow = w->parent;
    if (!ow) return;
    if (w->unicode) {
        NMTTDIW_ *nm = kzalloc(sizeof *nm); if (!nm) return;
        nm->h.hwnd = (uintptr_t)w; nm->h.id = w->id; nm->h.code = (UINT)-530; nm->lParam = tool->lparam;
        send(ow, 0x4E, w->id, (LRESULT)nm);
        if (nm->lpszText && (intptr_t)nm->lpszText != -1) w2u(nm->lpszText, out, cap); else w2u(nm->szText, out, cap);
        kfree(nm);
    } else {
        NMTTDIA_ *nm = kzalloc(sizeof *nm); if (!nm) return;
        nm->h.hwnd = (uintptr_t)w; nm->h.id = w->id; nm->h.code = (UINT)-520; nm->lParam = tool->lparam;
        send(ow, 0x4E, w->id, (LRESULT)nm);
        if (nm->lpszText && (intptr_t)nm->lpszText != -1) strlcpy(out, nm->lpszText, cap); else strlcpy(out, nm->szText, cap);
        kfree(nm);
    }
}
static void tt_hide(w32win_t *w, tt_t *t) {
    t->pending = false;
    if (w->top) { w->top->flags |= WF_HIDDEN; wm_set_timer(w->top, 0, NULL); wm_need_redraw = true; }
    if (t->visible) t->visible = false;
}
static void tt_show(w32win_t *w, tt_t *t, int idx) {
    if (idx < 0 || idx >= t->n || !t->tool[idx].present) return;
    char text[1024]; tt_tool_text(w, &t->tool[idx], text, sizeof text);
    if (!text[0]) { tt_hide(w, t); return; }
    strlcpy(t->show_text, text, sizeof t->show_text);
    int f = ctl_font(w), fh = font_height(f);
    int maxw = t->maxwidth > 0 ? t->maxwidth : 0;
    int tw = 0; const char *p = text; while (*p) { const char *nl = strchr(p, '\n'); int n = nl ? (int)(nl - p) : (int)strlen(p); int lw = text_width_n(f, p, n); if (lw > tw) tw = lw; if (!nl) break; p = nl + 1; }
    if (maxw > 0 && tw > maxw) tw = maxw;
    int th = text_wrapped_height(f, MAX(1, tw), text, 0);
    int title_h = t->title[0] ? font_height(FONT_UI_BOLD) + 2 : 0;
    int bw = MAX(18, tw + t->margin.l + t->margin.r), bh = MAX(16, th + title_h + t->margin.t + t->margin.b);
    int sx, sy;
    if (t->tracked) { sx = t->track_x; sy = t->track_y; }
    else {
        w32win_t *target = W(t->tool[idx].hwnd);
        int px = wm_mouse_x + 12, py = wm_mouse_y + 16;
        if (target && target->top) {
            rect_t cr = wm_client_rect(target->top); int ox, oy; abs_origin(target, &ox, &oy);
            RECT32 tr = t->tool[idx].rect; if (tr.l == 0 && tr.t == 0 && tr.r == 0 && tr.b == 0) { tr.l = 0; tr.t = 0; tr.r = target->w; tr.b = target->h; }
            px = cr.x + ox + tr.l + (tr.r - tr.l) / 2 - bw / 2; py = cr.y + oy + tr.b + 2;
        }
        sx = px; sy = py;
    }
    if (sx + bw > SCREEN_W) sx = MAX(0, SCREEN_W - bw); if (sx < 0) sx = 0;
    if (sy + bh > SCREEN_H - T.taskbar_h) sy = MAX(0, sy - bh - 24); if (sy < 0) sy = 0;
    if (!w->top) return;
    w->top->x = sx; w->top->y = sy;
    wm_resize_client(w->top, bw, bh);
    w->visible = true; t->visible = true; t->cur = idx; t->pending = false;
    w->top->flags &= ~WF_HIDDEN; wm_set_timer(w->top, 0, NULL); wm_need_redraw = true;
    draw_control(w);
}
static void draw_tooltip(w32win_t *w, canvas_t *s, rect_t r, int f) {
    tt_t *t = TT(w);
    fill_rect(s, r.x, r.y, r.w, r.h, t->bk);
    draw_rect(s, r.x, r.y, r.w, r.h, RGB(90, 90, 90));
    int x = r.x + t->margin.l, y = r.y + t->margin.t;
    if (t->title[0]) { draw_text(s, FONT_UI_BOLD, x, y, t->title, t->fg); y += font_height(FONT_UI_BOLD) + 2; }
    int maxw = MAX(1, r.w - t->margin.l - t->margin.r);
    rect_t old = canvas_push_clip(s, R(x, y, maxw, MAX(0, r.y + r.h - t->margin.b - y)));
    draw_text_wrapped(s, f, x, y, maxw, t->show_text, t->fg, 0);
    s->clip = old;
}
static void tooltip_timer_cb(window_t *win) {
    w32win_t *w = win ? win->w32 : NULL; if (!w || w->destroyed || w->ctl != CTL_TOOLTIP) return;
    tt_t *t = TT(w); if (!t->pending || !t->enabled) return;
    t->pending = false;
    if (t->hover_tool >= 0 && t->hover_tool < t->n) tt_show(w, t, t->hover_tool);
}
static void tooltip_hover_update(window_t *win, int mx, int my, int type) {
    if (!win || !win->w32) return;
    w32win_t *tw = win->w32; if (tw->ctl == CTL_TOOLTIP) return;
    for (w32win_t *w = all_wins; w; w = w->all_next) {
        if (w->destroyed || w->parent || w->ctl != CTL_TOOLTIP || w->proc != tw->proc) continue;
        tt_t *t = TT(w); int hit = -1;
        if (type != ME_LEAVE && t->enabled) {
            for (int i = 0; i < t->n; i++) {
                tt_tool_t *tl = &t->tool[i]; if (!tl->present || !tl->hwnd) continue;
                w32win_t *th = W(tl->hwnd); if (!th || th->destroyed || top_of(th) != tw) continue;
                int ox, oy; abs_origin(th, &ox, &oy);
                RECT32 tr = tl->rect; if (tr.l == 0 && tr.t == 0 && tr.r == 0 && tr.b == 0) { tr.l = 0; tr.t = 0; tr.r = th->w; tr.b = th->h; }
                rect_t sr = R(ox + tr.l, oy + tr.t, tr.r - tr.l, tr.b - tr.t);
                if (mx >= sr.x && mx < sr.x + sr.w && my >= sr.y && my < sr.y + sr.h) { hit = i; break; }
            }
        }
        if (hit >= 0) {
            if (t->hover_win != win || t->hover_tool != hit) {
                if (t->visible) tt_hide(w, t);
                t->hover_win = win; t->hover_tool = hit; t->cur = hit; t->tracked = false; t->pending = true;
                if (w->top) wm_set_timer(w->top, (uint32_t)MAX(10, t->delay_initial), tooltip_timer_cb);
            }
        } else if (t->visible || t->pending) {
            if (t->visible) tt_hide(w, t);
            else { t->pending = false; if (w->top) wm_set_timer(w->top, 0, NULL); }
            t->hover_tool = -1; t->hover_win = NULL;
        }
    }
}
static bool tooltip_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    tt_t *t = TT(w);
    switch (m) {
    case 0x401: t->enabled = wp != 0; if (!t->enabled) tt_hide(w, t); *res = 0; return true;   /* TTM_ACTIVATE */
    case 0x403: { int ty = (int)wp; int v = (int)lp; if (ty == 0) { t->delay_initial = MAX(10, v); t->delay_autopop = MAX(500, v * 10); t->delay_reshow = MAX(10, v / 5); } else if (ty == 1) t->delay_reshow = MAX(10, v); else if (ty == 2) t->delay_autopop = MAX(100, v); else if (ty == 3) t->delay_initial = MAX(10, v); *res = 0; return true; }   /* SETDELAYTIME */
    case 0x404: case 0x432: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!ti) { *res = 0; return true; }
        int i = tt_find(t, ti->hwnd, ti->uId);
        if (i < 0) { if (t->n >= 32) { *res = 0; return true; } i = t->n++; memset(&t->tool[i], 0, sizeof(tt_tool_t)); }
        t->tool[i].present = true; tt_info_to_tool(w, &t->tool[i], ti, m == 0x432); *res = 1; return true; }
    case 0x405: case 0x433: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!ti) { *res = 0; return true; }
        int i = tt_find(t, ti->hwnd, ti->uId); if (i < 0) { *res = 0; return true; }
        if (t->visible && t->cur == i) tt_hide(w, t);
        memmove(&t->tool[i], &t->tool[i + 1], (size_t)(t->n - i - 1) * sizeof(tt_tool_t)); t->n--;
        if (t->cur == i) t->cur = -1; else if (t->cur > i) t->cur--;
        if (t->hover_tool == i) t->hover_tool = -1; else if (t->hover_tool > i) t->hover_tool--;
        *res = 1; return true; }
    case 0x406: case 0x434: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!ti) { *res = 0; return true; }
        int i = tt_find(t, ti->hwnd, ti->uId); if (i < 0) { *res = 0; return true; } t->tool[i].rect = ti->rect; *res = 1; return true; }
    case 0x408: case 0x435: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!ti) { *res = 0; return true; }
        int i = tt_find(t, ti->hwnd, ti->uId); if (i < 0) { *res = 0; return true; }
        tt_tool_to_info(w, &t->tool[i], ti, m == 0x435); *res = 1; return true; }
    case 0x409: case 0x436: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!ti) { *res = 0; return true; }
        int i = tt_find(t, ti->hwnd, ti->uId); if (i < 0) { *res = 0; return true; }
        tt_info_to_tool(w, &t->tool[i], ti, m == 0x436); if (t->visible && t->cur == i) tt_show(w, t, i); *res = 1; return true; }
    case 0x40A: case 0x437: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!ti) { *res = 0; return true; }
        int i = tt_find(t, ti->hwnd, ti->uId); if (i < 0) { *res = 0; return true; }
        ti->uFlags = t->tool[i].flags; ti->rect = t->tool[i].rect; *res = 1; return true; }
    case 0x40B: case 0x438: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!ti) { *res = 0; return true; }
        int i = tt_find(t, ti->hwnd, ti->uId); if (i < 0) i = t->cur; if (i < 0 || i >= t->n) { *res = 0; return true; }
        char txt[512]; tt_tool_text(w, &t->tool[i], txt, sizeof txt); if (ti->lpszText && (uintptr_t)ti->lpszText > 0x10000) { if (w->unicode) u2w(txt, (WCHAR *)ti->lpszText, 512); else strlcpy((char *)ti->lpszText, txt, 512); } *res = 0; return true; }
    case 0x40C: case 0x439: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!ti) { *res = 0; return true; }
        int i = tt_find(t, ti->hwnd, ti->uId); if (i < 0) { *res = 0; return true; }
        tt_info_to_tool(w, &t->tool[i], ti, m == 0x439); if (t->visible && t->cur == i) tt_show(w, t, i); *res = 1; return true; }
    case 0x40D: *res = t->n; return true;   /* GETTOOLCOUNT */
    case 0x40E: case 0x43A: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; int idx = (int)wp; if (!ti || idx < 0 || idx >= t->n || !t->tool[idx].present) { *res = 0; return true; } tt_tool_to_info(w, &t->tool[idx], ti, m == 0x43A); *res = 1; return true; }
    case 0x40F: case 0x43B: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; int idx = t->cur >= 0 && t->cur < t->n ? t->cur : 0; if (!ti || idx >= t->n || !t->tool[idx].present) { *res = 0; return true; } tt_tool_to_info(w, &t->tool[idx], ti, m == 0x43B); *res = 1; return true; }
    case 0x410: { LONG *pt = (LONG *)lp; HWND hit = 0; if (pt) { for (w32win_t *x = all_wins; x; x = x->all_next) if (!x->parent && !x->destroyed && x->ctl != CTL_TOOLTIP && x->visible && x->top) { rect_t cr = wm_client_rect(x->top); if (pt[0] >= x->top->x && pt[0] < x->top->x + x->top->w && pt[1] >= x->top->y && pt[1] < x->top->y + x->top->h) { hit = (HWND)x; break; } (void)cr; } } *res = (LRESULT)hit; return true; }
    case 0x411: { TTTOOLINFO_ *ti = (TTTOOLINFO_ *)lp; if (!wp) { t->tracked = false; tt_hide(w, t); *res = 0; return true; }
        if (!ti) { *res = 0; return true; } int i = tt_find(t, ti->hwnd, ti->uId);
        if (i < 0) { if (t->n >= 32) { *res = 0; return true; } i = t->n++; memset(&t->tool[i], 0, sizeof(tt_tool_t)); t->tool[i].present = true; tt_info_to_tool(w, &t->tool[i], ti, w->unicode); }
        t->tracked = true; tt_show(w, t, i); *res = 0; return true; }
    case 0x412: t->track_x = (int)(int16_t)(lp & 0xFFFF); t->track_y = (int)(int16_t)((lp >> 16) & 0xFFFF); if (t->visible) tt_show(w, t, t->cur); *res = 0; return true;   /* TRACKPOSITION */
    case 0x413: t->bk = cref((COLORREF)lp); if (t->visible) draw_control(w); *res = 0; return true;
    case 0x414: t->fg = cref((COLORREF)lp); if (t->visible) draw_control(w); *res = 0; return true;
    case 0x415: { int ty = (int)wp; *res = ty == 1 ? t->delay_reshow : ty == 2 ? t->delay_autopop : t->delay_initial; return true; }
    case 0x416: *res = (LRESULT)colref(t->bk); return true;
    case 0x417: *res = (LRESULT)colref(t->fg); return true;
    case 0x418: t->maxwidth = (int)lp; *res = 0; return true;
    case 0x419: *res = t->maxwidth; return true;
    case 0x41A: if (lp) t->margin = *(RECT32 *)lp; *res = 0; return true;
    case 0x41B: if (lp) *(RECT32 *)lp = t->margin; *res = 0; return true;
    case 0x41C: tt_hide(w, t); *res = 0; return true;   /* POP */
    case 0x41D: if (t->visible) draw_control(w); *res = 0; return true;   /* UPDATE */
    case 0x41E: { int *sz = (int *)lp; if (sz) { int idx = t->cur >= 0 ? t->cur : 0; char tx[512]; if (idx < t->n) tt_tool_text(w, &t->tool[idx], tx, sizeof tx); else tx[0] = 0; int w0 = text_width(ctl_font(w), tx) + t->margin.l + t->margin.r; sz[0] = MAX(18, w0); sz[1] = font_height(ctl_font(w)) + t->margin.t + t->margin.b; } *res = 1; return true; }
    case 0x41F: { RECT32 *r = (RECT32 *)lp; if (r) { if (wp) { r->l += t->margin.l; r->t += t->margin.t; r->r -= t->margin.r; r->b -= t->margin.b; } else { r->l -= t->margin.l; r->t -= t->margin.t; r->r += t->margin.r; r->b += t->margin.b; } } *res = 1; return true; }
    case 0x420: case 0x421: { t->icon = (int)wp; if (lp) { if (m == 0x421) w2u((const WCHAR *)lp, t->title, sizeof t->title); else strlcpy(t->title, (const char *)lp, sizeof t->title); } if (t->visible) { tt_show(w, t, t->cur); } *res = 1; return true; }
    case 0x422: { int idx = t->cur >= 0 && t->cur < t->n ? t->cur : 0; if (idx < t->n) tt_show(w, t, idx); *res = 0; return true; }   /* POPUP */
    case 0x423: *res = 0; return true;      /* GETTITLE */
    }
    if (m >= 0x400 && m < 0x440) { *res = 0; return true; }
    return false;
}

/* ================================================================ dispatch (called from user32.c) */
static int cc_class(const char *n) {
    static const struct { const char *name; int ctl; } t[] = {
        { "ToolbarWindow32", CTL_TOOLBAR }, { "msctls_statusbar32", CTL_STATUS }, { "ReBarWindow32", CTL_REBAR }, { "msctls_progress32", CTL_PROGRESS },
        { "msctls_trackbar32", CTL_TRACKBAR }, { "msctls_updown32", CTL_UPDOWN }, { "SysTabControl32", CTL_TAB }, { "SysListView32", CTL_LISTVIEW },
        { "SysHeader32", CTL_HEADER }, { "tooltips_class32", CTL_TOOLTIP }, { "SysLink", CTL_LINK }, { "SysDateTimePick32", CTL_DATETIME }, { "SysMonthCal32", CTL_MONTHCAL },
        { "SysIPAddress32", CTL_IPADDR }, { "msctls_hotkey32", CTL_HOTKEY }, { "SysAnimate32", CTL_QUIET }, { "SysPager", CTL_QUIET }, { "NativeFontCtl", CTL_QUIET },
        { "ComboLBox", CTL_LISTBOX }, { "RICHEDIT50W", CTL_EDIT }, { "RichEdit", CTL_EDIT }, { "RICHEDIT", CTL_EDIT }, { "RichEdit20", CTL_EDIT }, { "MDIClient", CTL_QUIET },
        { "DirectUIHWND", CTL_QUIET }, { "Scrollbar", 7 },
    };
    for (unsigned i = 0; i < ARRAY_LEN(t); i++) if (!strcasecmp(n, t[i].name)) return t[i].ctl;
    if (!strncasecmp(n, "RichEdit", 8)) return CTL_EDIT;
    if (!strncasecmp(n, "msctls_", 7)) return CTL_QUIET;
    return -1;
}
static const char *cc_class_name(int ctl) {
    switch (ctl) { case CTL_TOOLBAR: return "ToolbarWindow32"; case CTL_STATUS: return "msctls_statusbar32"; case CTL_REBAR: return "ReBarWindow32"; case CTL_PROGRESS: return "msctls_progress32";
    case CTL_TRACKBAR: return "msctls_trackbar32"; case CTL_UPDOWN: return "msctls_updown32"; case CTL_TAB: return "SysTabControl32"; case CTL_LISTVIEW: return "SysListView32";
    case CTL_HEADER: return "SysHeader32"; case CTL_TOOLTIP: return "tooltips_class32";
    case CTL_MONTHCAL: return "SysMonthCal32"; case CTL_DATETIME: return "SysDateTimePick32"; case CTL_IPADDR: return "SysIPAddress32";
    case CTL_HOTKEY: return "msctls_hotkey32"; case CTL_LINK: return "SysLink"; }
    return "Static";
}
static void cc_created(w32win_t *w) {
    if (w->ctl == CTL_TOOLBAR) tb_layout(w);
    else if (w->ctl == CTL_STATUS) sb_layout(w);
    else if (w->ctl == CTL_REBAR) rb_layout(w);
    else if (w->ctl == CTL_MONTHCAL) MC(w);
    else if (w->ctl == CTL_DATETIME) DT(w);
    else if (w->ctl == CTL_IPADDR) IPW(w);
    else if (w->ctl == CTL_HOTKEY) HKW(w);
    else if (w->ctl == CTL_LINK) LNK(w);
    else if (w->ctl == CTL_TOOLTIP) TT(w);
}
static void cc_draw(w32win_t *c, canvas_t *s, rect_t r, int f) {
    switch (c->ctl) {
    case CTL_TOOLBAR: draw_toolbar(c, s, r, f); break;
    case CTL_STATUS: draw_status(c, s, r, f); break;
    case CTL_REBAR: draw_rebar(c, s, r, f); break;
    case CTL_PROGRESS: cc_draw_progress(c, s, r); break;
    case CTL_TRACKBAR: draw_trackbar(c, s, r); break;
    case CTL_UPDOWN: draw_updown(c, s, r); break;
    case CTL_TAB: draw_tabs(c, s, r, f); break;
    case CTL_LISTVIEW: draw_listview(c, s, r, f); break;
    case CTL_HEADER: draw_header(c, s, r, f); break;
    case CTL_MONTHCAL: draw_monthcal(c, s, r, f); break;
    case CTL_DATETIME: draw_datetime(c, s, r, f); break;
    case CTL_IPADDR: ip_draw(c, s, r, f); break;
    case CTL_HOTKEY: draw_hotkey(c, s, r, f); break;
    case CTL_LINK: draw_link(c, s, r, f); break;
    case CTL_TOOLTIP: draw_tooltip(c, s, r, f); break;
    default: break;
    }
}
static bool cc_msg(w32win_t *w, UINT m, WPARAM wp, LPARAM lp, LRESULT *res) {
    if (m == WM_CC_NOTIFY) {                                       /* a queued notification: now in the program's task */
        NMHDR32 *nm = (NMHDR32 *)lp;
        *res = w->parent && W((uintptr_t)w->parent) ? send(w->parent, 0x4E, nm->id, lp) : 0;
        kfree(nm); return true;
    }
    switch (w->ctl) {
    case CTL_TOOLBAR: return toolbar_msg(w, m, wp, lp, res);
    case CTL_STATUS: return status_msg(w, m, wp, lp, res);
    case CTL_REBAR: return rebar_msg(w, m, wp, lp, res);
    case CTL_PROGRESS: return progress_msg(w, m, wp, lp, res);
    case CTL_TRACKBAR: return trackbar_msg(w, m, wp, lp, res);
    case CTL_UPDOWN: return updown_msg(w, m, wp, lp, res);
    case CTL_TAB: return tab_msg(w, m, wp, lp, res);
    case CTL_LISTVIEW: return listview_msg(w, m, wp, lp, res);
    case CTL_HEADER: return header_msg(w, m, wp, lp, res);
    case CTL_MONTHCAL: return monthcal_msg(w, m, wp, lp, res);
    case CTL_DATETIME: return datetime_msg(w, m, wp, lp, res);
    case CTL_IPADDR: return ip_msg(w, m, wp, lp, res);
    case CTL_HOTKEY: return hotkey_msg(w, m, wp, lp, res);
    case CTL_TOOLTIP: return tooltip_msg(w, m, wp, lp, res);
    case CTL_LINK: if (m == 0x408) { *res = 0; return true; } return false;
    case CTL_QUIET:
        if (m >= 0x400 && m < 0x2100) { *res = 0; return true; }
        return false;
    }
    return false;
}
static bool cc_mouse(w32win_t *w, int type, int lx, int ly, int btn) {
    if (!w->enabled) return true;
    switch (w->ctl) {
    case CTL_TOOLBAR: return toolbar_mouse(w, type, lx, ly, btn);
    case CTL_TRACKBAR: return trackbar_mouse(w, type, lx, ly, btn);
    case CTL_UPDOWN: return updown_mouse(w, type, lx, ly, btn);
    case CTL_TAB: return tab_mouse(w, type, lx, ly, btn);
    case CTL_LISTVIEW: return listview_mouse(w, type, lx, ly, btn);
    case CTL_HEADER: return header_mouse(w, type, lx, ly, btn);
    case CTL_MONTHCAL: return monthcal_mouse(w, type, lx, ly, btn);
    case CTL_DATETIME: return datetime_mouse(w, type, lx, ly, btn);
    case CTL_IPADDR: return ip_mouse(w, type, lx, ly, btn);
    case CTL_HOTKEY: return hotkey_mouse(w, type, lx, ly, btn);
    case CTL_LINK: return link_mouse(w, type, lx, ly, btn);
    }
    return true;
}
static bool cc_key(w32win_t *w, key_event_t *e) {
    if (w->ctl == CTL_LISTVIEW) return listview_key(w, e);
    if (w->ctl == CTL_DATETIME) return datetime_key(w, e);
    if (w->ctl == CTL_IPADDR) return ip_key(w, e);
    if (w->ctl == CTL_HOTKEY) return hotkey_key(w, e);
    if (w->ctl == CTL_MONTHCAL) {
        if (!e->pressed) return true; mc_t *m = MC(w); int k = e->key;
        CC_SYSTIME st; memset(&st, 0, sizeof st); st.wYear = (WORD)m->sel_y; st.wMonth = (WORD)m->sel_m; st.wDay = (WORD)m->sel_d;
        bool nav = true;
        if (k == KEY_LEFT) cc_add_day(&st, -1); else if (k == KEY_RIGHT) cc_add_day(&st, 1);
        else if (k == KEY_UP) cc_add_day(&st, -7); else if (k == KEY_DOWN) cc_add_day(&st, 7);
        else if (k == KEY_PGUP) cc_add_month(&st, -m->delta); else if (k == KEY_PGDN) cc_add_month(&st, m->delta);
        else if (k == KEY_HOME) { st.wDay = 1; cc_norm_date(&st); } else if (k == KEY_END) { st.wDay = (WORD)cc_dim(st.wYear, st.wMonth); cc_norm_date(&st); }
        else if (k == KEY_ENTER) { mc_notify(w, -746); nav = false; } else nav = false;
        if (nav) { bool ch = st.wYear != m->sel_y || st.wMonth != m->sel_m || st.wDay != m->sel_d; m->sel_y = st.wYear; m->sel_m = st.wMonth; m->sel_d = st.wDay; m->year = st.wYear; m->month = st.wMonth; draw_control(w); if (ch) mc_notify(w, -749); }
        return true;
    }
    if (w->ctl == CTL_LINK) {
        if (!e->pressed) return true;
        link_t *l = LNK(w);
        if (e->key == KEY_ENTER && l->nlinks > 0) { link_notify(w, -2, 0); if (l->links[0].url[0] && (!strncasecmp(l->links[0].url, "http://", 7) || !strncasecmp(l->links[0].url, "https://", 8))) shell_open(l->links[0].url, NULL); return true; }
        return false;
    }
    return false;
}
