/* Customize Icons: browse every icon and give any of them its own picture. */
#include "kernel.h"
#include "gfx.h"
#include "theme.h"
#include "wm.h"
#include "apps.h"

void file_dialog(const char *title, const char *initial, bool save, const char *ext, void (*cb)(void *ctx, const char *path), void *ctx);

static const char *const icon_names[ICON_COUNT] = {
    "Computer", "Folder", "Open Folder", "My Documents", "Recycle Bin",
    "Full Recycle Bin", "Text File", "Notepad", "Terminal", "Control Panel",
    "Calculator", "Paint", "Task Manager", "Application", "Script",
    "Disk Image", "App Bundle", "Hard Drive", "Disk Image Drive", "Help",
    "Run", "Search", "Power", "Log Off", "Restart",
    "Information", "Warning", "Error", "Question", "System",
    "Network", "Hardware", "Programs", "Users", "Appearance",
    "Clock", "Ease of Access", "Display", "Mouse", "Keyboard",
    "Sound", "Devices", "Date and Time", "Taskbar", "Fonts",
    "Image File", "File", "System File", "WRLD Logo", "Start Logo",
    "Back", "Forward", "Up", "Go", "", "", "", "",
    "About", "Explorer", "Games", "Desktop", "Shell Folder",
    "Setup", "Browser", "Stop", "Refresh", "Home",
    "Lock", "Media Player", "Music File", "Package", "WordPad",
    "CD Drive", "USB Drive", "Cards", "Pinball", "FPS",
    "Zip Folder", "Movie Maker", "My Music", "My Videos", "My Pictures",
    "Shield Good", "Shield Warning", "Shield Bad", "WRLD NES", "WRLD GBA",
    "WRLD Atari", "WRLD Coleco", "Downloads", "WRLD SNES", "Disk",
    "Partition", "Volume", "New Volume", "Format", "Check",
    "Extend", "Shrink", "Delete", "Adblock Zero", "Shield Zero",
};

typedef struct { window_t *win; int sel, scroll, cols; } ic_t;
static window_t *ic_win;

typedef struct { window_t *w; int icon; } pick_ctx_t;
static pick_ctx_t pick;

static void pick_cb(void *ctx, const char *path) {
    pick_ctx_t *p = ctx;
    char err[120];
    if (!icon_custom_set_for_icon(p->icon, path, err, sizeof err)) {
        char m[240];
        snprintf(m, sizeof m, "That picture cannot be used: %s", err);
        msgbox("Custom icon", m, MBI_WARNING, MBX_OK, NULL, NULL);
        return;
    }
    if (p->w && wm_alive(p->w)) p->w->dirty = true;
    if (ic_win && wm_alive(ic_win)) ic_win->dirty = true;
    wm_redraw_all();
}

static void choose_picture(window_t *w, int icon) {
    if (icon < 0 || icon >= ICON_COUNT || !icon_names[icon][0]) return;
    char title[160];
    snprintf(title, sizeof title, "Choose a picture for %s", icon_names[icon]);
    pick.w = w;
    pick.icon = icon;
    file_dialog(title, USER_DOCS, false, NULL, pick_cb, &pick);
}

static void ic_paint(window_t *w) {
    ic_t *c = w->data;
    canvas_t *s = w->surf;
    gfx_clear(s, T.window_bg);

    uint32_t dim = T.high_contrast ? T.text : mix(T.text, T.window_bg, 55);
    draw_text(s, FONT_UI_BOLD, 16, 12, "Customize icons", T.link_head);
    int sub_bottom = 30 + draw_text_wrapped(s, FONT_SMALL, 16, 30, s->w - 110,
        "Select an icon, then choose any picture you like for it. Custom pictures replace that icon in every style. Double-click an icon as a shortcut.",
        dim, 2);
    if (ui_button(w, R(s->w - 90, 10, 74, 26), "Done")) wm_close(w);

    int icons[ICON_COUNT], nicons = 0;
    for (int i = 0; i < ICON_COUNT; i++)
        if (!(i >= ICON_USER_FLOWER && i <= ICON_USER_MOUNTAIN) && icon_names[i][0]) icons[nicons++] = i;

    int grid_x = 14;
    int grid_y = MAX(58, sub_bottom + 2);
    int grid_w = s->w - 28 - 18;
    int grid_h = s->h - 104 - grid_y;
    if (grid_h < 40) grid_h = 40;
    int cols = MAX(1, grid_w / 86);
    if (cols > nicons) cols = MAX(1, nicons);
    c->cols = cols;
    int tile_w = MAX(1, grid_w / cols);
    int tile_h = 76;
    int vis_rows = MAX(1, grid_h / tile_h);
    int total_rows = (nicons + cols - 1) / cols;
    int max_scroll = MAX(0, total_rows - vis_rows);
    rect_t grid = R(grid_x, grid_y, grid_w, grid_h);

    if (ui_hover(w, grid) && w->ui.wheel) {
        c->scroll = CLAMP(c->scroll + w->ui.wheel * 2, 0, max_scroll);
        w->dirty = true;
    }
    c->scroll = CLAMP(c->scroll, 0, max_scroll);

    int open_for = -1;
    rect_t old = canvas_push_clip(s, grid);
    for (int rr = 0; rr <= vis_rows; rr++) {
        int row = c->scroll + rr;
        for (int col = 0; col < cols; col++) {
            int idx = row * cols + col;
            if (row >= total_rows || idx >= nicons) {
                /* keep the widget id count stable while scrolling (scrollbar drag) */
                ui_click_area(w, R(-1, -1, 0, 0));
                continue;
            }
            int icon = icons[idx];
            rect_t tile = R(grid_x + col * tile_w, grid_y + rr * tile_h, tile_w, tile_h);
            bool hot = ui_hover(w, tile) && pt_in(grid, w->ui.mx, w->ui.my);
            bool clicked = ui_click_area(w, tile);
            if (clicked) { c->sel = icon; w->dirty = true; }
            if (hot && w->ui.dblclick) { c->sel = icon; open_for = icon; w->dirty = true; }
            bool sel = c->sel == icon;
            if (sel) {
                if (T.classic) { fill_rect(s, tile.x + 2, tile.y + 2, tile.w - 4, tile.h - 4, T.select); draw_rect(s, tile.x + 2, tile.y + 2, tile.w - 4, tile.h - 4, T.select_text); }
                else fill_round_rect(s, tile.x + 2, tile.y + 2, tile.w - 4, tile.h - 4, 6, T.select);
            } else if (hot) {
                if (T.classic) fill_rect(s, tile.x + 2, tile.y + 2, tile.w - 4, tile.h - 4, T.face_light);
                else fill_round_rect(s, tile.x + 2, tile.y + 2, tile.w - 4, tile.h - 4, 6, T.face_light);
            }
            int ix = tile.x + (tile.w - 48) / 2, iy = tile.y + 8;
            draw_icon(s, icon, 48, ix, iy);
            if (icon_custom_has_picture(icon)) {
                int cx = tile.x + tile.w - 14, cy = tile.y + 12;
                uint32_t dot = sel ? T.select_text : T.link;
                fill_circle(s, cx, cy, 4, dot);
                draw_circle(s, cx, cy, 4, darken(dot, 110));
            }
            const char *nm = icon_names[icon];
            uint32_t fg = sel ? T.select_text : T.text;
            int maxw = tile.w - 8;
            int tw = text_width(FONT_SMALL, nm);
            int ly = tile.y + 60 + (14 - font_height(FONT_SMALL)) / 2;
            if (tw <= maxw) draw_text(s, FONT_SMALL, tile.x + (tile.w - tw) / 2, ly, nm, fg);
            else draw_text_ellipsis(s, FONT_SMALL, tile.x + 4, ly, maxw, nm, fg);
        }
    }
    s->clip = old;

    if (total_rows > vis_rows) {
        if (ui_vscroll_jump(w, R(grid_x + grid_w + 2, grid_y, 17, grid_h), &c->scroll, total_rows, vis_rows))
            w->dirty = true;
    }

    /* bottom panel */
    int by = s->h;
    hline(s, 14, by - 100, s->w - 28, T.face_dark);
    rect_t pv = R(16, by - 88, 80, 80);
    draw_sunken_box(s, pv, T.window_bg);
    draw_icon(s, c->sel, 64, pv.x + 8, pv.y + 8);
    if (c->sel >= 0 && c->sel < ICON_COUNT)
        draw_text(s, FONT_UI_BOLD, 108, by - 86, icon_names[c->sel], T.text);
    if (icon_custom_has_picture(c->sel)) {
        draw_text(s, FONT_UI, 108, by - 68, "Custom picture assigned", T.link);
    } else {
        draw_text(s, FONT_UI, 108, by - 68, "Using the current style icon", T.gray_text);
    }

    int bx = 108;
    if (ui_button(w, R(bx, by - 46, 140, 26), "Choose picture...")) open_for = c->sel;
    bx += 146;
    if (ui_button_ex(w, R(bx, by - 46, 100, 26), "Reset icon", icon_custom_has_picture(c->sel), false)) {
        icon_custom_remove_for_icon(c->sel);
        wm_redraw_all();
        w->dirty = true;
    }
    bx += 106;
    if (ui_button(w, R(bx, by - 46, 90, 26), "Reset all")) {
        icon_custom_remove_all();
        wm_redraw_all();
        w->dirty = true;
    }

    if (open_for >= 0) choose_picture(w, open_for);
}

static void ic_destroy(window_t *w) {
    if (ic_win == w) ic_win = NULL;
    kfree(w->data);
    w->data = NULL;
}

void icon_customizer_open(void) {
    if (ic_win && wm_alive(ic_win)) { wm_focus(ic_win); return; }
    ic_t *c = kzalloc(sizeof *c);
    if (!c) return;
    window_t *w = wm_create("Customize Icons", -1, -1, 640, 470, WF_RESIZABLE);
    if (!w) { kfree(c); return; }
    c->win = w;
    c->sel = ICON_COMPUTER;
    c->scroll = 0;
    c->cols = 1;
    w->min_w = 460;
    w->min_h = 320;
    w->data = c;
    w->paint = ic_paint;
    w->destroy = ic_destroy;
    w->icon = ICON_CP_APPEARANCE;
    wm_center(w);
    ic_win = w;
}
