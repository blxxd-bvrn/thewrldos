/* Character Map: every character of a font, by Unicode block; pick some and copy them to
 * the clipboard, to paste into Notepad, WordPad or a web page. */
#include "kernel.h"
#include "gfx.h"
#include "theme.h"
#include "wm.h"
#include "apps.h"

#define CM_MAX_FAMILIES 32
static const char *cm_font_names[CM_MAX_FAMILIES];
static int cm_nfam;
static void cm_load_font_names(void) {
    cm_nfam = MIN(font_family_count(), CM_MAX_FAMILIES);
    for (int i = 0; i < cm_nfam; i++) cm_font_names[i] = font_family_name(i);
}
static const struct { const char *name; uint32_t lo, hi; } blocks[] = {
    { "All characters", 0x20, 0x2FFF },
    { "Basic Latin", 0x20, 0x7E }, { "Latin-1 Supplement", 0xA0, 0xFF }, { "Latin Extended-A", 0x100, 0x17F },
    { "Latin Extended-B", 0x180, 0x24F }, { "IPA Extensions", 0x250, 0x2AF }, { "Spacing Modifier Letters", 0x2B0, 0x2FF },
    { "Greek and Coptic", 0x370, 0x3FF }, { "Cyrillic", 0x400, 0x52F }, { "Hebrew", 0x590, 0x5FF }, { "Arabic", 0x600, 0x6FF },
    { "Latin Extended Additional", 0x1E00, 0x1EFF }, { "General Punctuation", 0x2000, 0x206F }, { "Superscripts and Subscripts", 0x2070, 0x209F },
    { "Currency Symbols", 0x20A0, 0x20CF }, { "Letterlike Symbols", 0x2100, 0x214F }, { "Number Forms", 0x2150, 0x218F },
    { "Arrows", 0x2190, 0x21FF }, { "Mathematical Operators", 0x2200, 0x22FF }, { "Miscellaneous Technical", 0x2300, 0x23FF },
    { "Box Drawing", 0x2500, 0x257F }, { "Block Elements", 0x2580, 0x259F }, { "Geometric Shapes", 0x25A0, 0x25FF },
    { "Miscellaneous Symbols", 0x2600, 0x26FF }, { "Dingbats", 0x2700, 0x27BF },
};
#define NBLOCKS ((int)ARRAY_LEN(blocks))
#define MAXCH 12288
#define COLS 20
#define CELL 26

typedef struct {
    int family, block, last_family, last_block; bool hide_missing, last_hide;
    uint32_t *cps; int n, sel, scroll;
    char copy[512];
    int grid_font, big_font;
} cm_t;
static window_t *cm_win;

static int utf8_put(char *o, uint32_t cp) {
    if (cp < 0x80) { o[0] = cp; return 1; }
    if (cp < 0x800) { o[0] = 0xC0 | cp >> 6; o[1] = 0x80 | (cp & 0x3F); return 2; }
    if (cp < 0x10000) { o[0] = 0xE0 | cp >> 12; o[1] = 0x80 | ((cp >> 6) & 0x3F); o[2] = 0x80 | (cp & 0x3F); return 3; }
    o[0] = 0xF0 | cp >> 18; o[1] = 0x80 | ((cp >> 12) & 0x3F); o[2] = 0x80 | ((cp >> 6) & 0x3F); o[3] = 0x80 | (cp & 0x3F); return 4;
}
static void cm_fill(cm_t *m) {
    m->grid_font = font_sized(m->family, 17, false, false);
    m->big_font = font_sized(m->family, 44, false, false);
    m->n = 0;
    for (uint32_t cp = blocks[m->block].lo; cp <= blocks[m->block].hi && m->n < MAXCH; cp++) {
        if (cp >= 0x7F && cp < 0xA0) continue;                    /* control characters */
        if (cp >= 0x300 && cp < 0x370) continue;                  /* combining marks: nothing to show alone */
        if (m->hide_missing && !font_has_char(m->grid_font, cp)) continue;
        m->cps[m->n++] = cp;
    }
    m->last_family = m->family; m->last_block = m->block; m->last_hide = m->hide_missing;
    m->sel = m->n ? 0 : -1; m->scroll = 0;
}
static void add_sel(cm_t *m) {
    if (m->sel < 0 || m->sel >= m->n) return;
    char b[5]; int l = utf8_put(b, m->cps[m->sel]);
    int cl = strlen(m->copy);
    if (cl + l < (int)sizeof m->copy) { memcpy(m->copy + cl, b, l); m->copy[cl + l] = 0; }
}
static void cm_paint(window_t *w) {
    cm_t *m = w->data; canvas_t *c = w->surf; ui_t *u = &w->ui;
    if (!cm_nfam) cm_load_font_names();
    if (m->family < 0 || m->family >= cm_nfam) m->family = 0;
    if (m->family != m->last_family || m->block != m->last_block || m->hide_missing != m->last_hide) cm_fill(m);
    gfx_clear(c, T.face);
    draw_text(c, FONT_UI, 10, 13, "Font:", T.text);
    ui_dropdown(w, R(50, 9, 200, 22), cm_font_names, cm_nfam, &m->family);
    draw_text(c, FONT_UI, 266, 13, "Group by:", T.text);
    const char *bn[NBLOCKS]; for (int i = 0; i < NBLOCKS; i++) bn[i] = blocks[i].name;
    ui_dropdown(w, R(330, 9, c->w - 340, 22), bn, NBLOCKS, &m->block);
    /* the grid */
    rect_t g = R(10, 40, COLS * CELL + 1, c->h - 40 - 112);
    int rows = (m->n + COLS - 1) / COLS, vis = MAX(1, (g.h - 1) / CELL);
    m->scroll = CLAMP(m->scroll, 0, MAX(0, rows - vis));
    fill_rect(c, g.x, g.y, g.w, vis * CELL + 1, T.window_bg);
    bool hot = u->in_window && pt_in(R(g.x, g.y, g.w, vis * CELL), u->mx, u->my);
    if (hot && u->wheel) m->scroll = CLAMP(m->scroll + u->wheel * 2, 0, MAX(0, rows - vis));
    if (hot && (u->pressed || u->dblclick)) {
        int i = (m->scroll + (u->my - g.y) / CELL) * COLS + (u->mx - g.x) / CELL;
        if (i >= 0 && i < m->n) { m->sel = i; if (u->dblclick) add_sel(m); }
    }
    rect_t old = canvas_push_clip(c, R(g.x, g.y, g.w, vis * CELL + 1));
    for (int r = 0; r <= vis; r++) hline(c, g.x, g.y + r * CELL, g.w, T.face_dark);
    for (int k = 0; k <= COLS; k++) vline(c, g.x + k * CELL, g.y, vis * CELL, T.face_dark);
    for (int i = m->scroll * COLS; i < m->n && i < (m->scroll + vis) * COLS; i++) {
        int col = i % COLS, row = i / COLS - m->scroll;
        rect_t cell = R(g.x + col * CELL + 1, g.y + row * CELL + 1, CELL - 1, CELL - 1);
        if (i == m->sel) fill_rect(c, cell.x, cell.y, cell.w, cell.h, T.select);
        char b[5]; int l = utf8_put(b, m->cps[i]); b[l] = 0;
        draw_text_centered(c, m->grid_font, cell, b, i == m->sel ? T.select_text : T.text);
    }
    c->clip = old;
    if (rows > vis) ui_vscroll(w, R(g.x + g.w + 2, g.y, 17, vis * CELL + 1), &m->scroll, rows, vis);
    /* the selected character, large */
    int px = g.x + g.w + 26, pw = c->w - px - 10;
    rect_t big = R(px, g.y, pw, MIN(pw, 120));
    draw_sunken_box(c, big, T.window_bg);
    if (m->sel >= 0 && m->sel < m->n) {
        char b[5]; int l = utf8_put(b, m->cps[m->sel]); b[l] = 0;
        draw_text_centered(c, m->big_font, R(big.x, big.y, big.w, big.h), b, T.text);
        char info[48]; snprintf(info, sizeof info, "U+%04X", m->cps[m->sel]);
        draw_text_centered(c, FONT_UI_BOLD, R(px, big.y + big.h + 6, pw, 18), info, T.text);
        snprintf(info, sizeof info, "Decimal %u", m->cps[m->sel]);
        draw_text_centered(c, FONT_SMALL, R(px, big.y + big.h + 26, pw, 16), info, T.gray_text);
        if (m->cps[m->sel] >= 0xA0 && m->cps[m->sel] <= 0xFF) {
            snprintf(info, sizeof info, "Keystroke: Alt+0%u", m->cps[m->sel]);
            draw_text_centered(c, FONT_SMALL, R(px, big.y + big.h + 42, pw, 16), info, T.gray_text);
        }
    }
    /* the bottom */
    int y = g.y + vis * CELL + 12;
    ui_checkbox(w, 10, y, "Hide characters this font does not have", &m->hide_missing);
    char cnt[48]; snprintf(cnt, sizeof cnt, "%d characters", m->n);
    draw_text(c, FONT_UI, c->w - 10 - text_width(FONT_UI, cnt), y + 1, cnt, T.gray_text);
    y += 28;
    draw_text(c, FONT_UI, 10, y + 4, "Characters to copy:", T.text);
    rect_t cb = R(140, y, c->w - 140 - 260, 24);
    draw_sunken_box(c, cb, T.window_bg);
    rect_t o2 = canvas_push_clip(c, R(cb.x + 2, cb.y + 1, cb.w - 4, cb.h - 2));
    int tw = text_width(FONT_UI, m->copy), off = tw > cb.w - 10 ? tw - (cb.w - 10) : 0;
    draw_text(c, FONT_UI, cb.x + 5 - off, cb.y + 5, m->copy, T.text);
    c->clip = o2;
    int bx = c->w - 252;
    if (ui_button_ex(w, R(bx, y, 76, 24), "Select", m->sel >= 0, false)) add_sel(m);
    if (ui_button_ex(w, R(bx + 82, y, 76, 24), "Copy", m->copy[0] != 0, false)) { clip_set_text(m->copy); notify_balloon("Character Map", "The characters are on the clipboard. Paste them with Ctrl+V."); }
    if (ui_button_ex(w, R(bx + 164, y, 76, 24), "Clear", m->copy[0] != 0, false)) m->copy[0] = 0;
    y += 32;
    draw_text(c, FONT_SMALL, 10, y, "Double-click a character (or press Enter) to add it. Backspace removes the last one.", T.gray_text);
}
static void cm_key(window_t *w, key_event_t *e) {
    if (!e->pressed) return;
    cm_t *m = w->data;
    int s = m->sel;
    if (e->key == KEY_RIGHT) s++;
    else if (e->key == KEY_LEFT) s--;
    else if (e->key == KEY_DOWN) s += COLS;
    else if (e->key == KEY_UP) s -= COLS;
    else if (e->key == KEY_HOME) s = 0;
    else if (e->key == KEY_END) s = m->n - 1;
    else if (e->key == KEY_ENTER || e->key == ' ') { add_sel(m); w->dirty = true; return; }
    else if (e->key == KEY_BACKSPACE) {
        int l = strlen(m->copy);
        while (l > 0 && ((uint8_t)m->copy[l - 1] & 0xC0) == 0x80) l--;
        if (l > 0) l--;
        m->copy[l] = 0;
        w->dirty = true;
        return;
    } else if ((e->mods & MOD_CTRL) && (e->ch == 'c' || e->ch == 'C' || e->ch == 3)) { if (m->copy[0]) clip_set_text(m->copy); return; }
    else return;
    if (!m->n) return;
    m->sel = CLAMP(s, 0, m->n - 1);
    canvas_t *c = w->surf;
    int vis = MAX(1, (c->h - 40 - 112 - 1) / CELL), row = m->sel / COLS;
    if (row < m->scroll) m->scroll = row;
    if (row >= m->scroll + vis) m->scroll = row - vis + 1;
    w->dirty = true;
}
static void cm_menu(window_t *w, int id) { (void)id; w->dirty = true; }
static void cm_destroy(window_t *w) { cm_t *m = w->data; kfree(m->cps); kfree(m); cm_win = NULL; }
void charmap_open(void) {
    if (cm_win && wm_alive(cm_win)) { wm_focus(cm_win); return; }
    cm_t *m = kzalloc(sizeof *m);
    if (!m) return;
    m->cps = kmalloc(MAXCH * sizeof *m->cps);
    if (!m->cps) { kfree(m); return; }
    m->block = 1; m->hide_missing = true;
    cm_fill(m);
    window_t *w = wm_create("Character Map", -1, -1, COLS * CELL + 210, 520, WF_NO_MAX);
    w->data = m; w->paint = cm_paint; w->key = cm_key; w->menu_cmd = cm_menu; w->destroy = cm_destroy; w->icon = ICON_CP_FONTS;
    cm_win = w;
}
