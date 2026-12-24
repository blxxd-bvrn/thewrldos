/* Native WRLD OS browser chrome for the WPE WebKit backend.
 *
 * The Linux wrldweb process renders only the page pixels and keeps the
 * WebKit/network state.  This file draws the browser controls with the real
 * WRLD OS widgets, theme, icon atlas and menu bar, and sends commands to the
 * browser process through the existing request file. */
#include "kernel.h"
#include "fs.h"
#include "gfx.h"
#include "wm.h"
#include "theme.h"
#include "apps.h"
#include "../../samples/linux-gnome/wrldwin.h"

#define TOP_H       WRLDWIN_CHROME_TOP
#define STATUS_H    WRLDWIN_CHROME_STATUS
#define SB_W        WRLDWIN_CHROME_SB
#define FIND_H      WRLDWIN_CHROME_FIND
#define TOOLBAR_H   34
#define TABS_H      30
#define MAX_CTABS   WRLDWIN_CHROME_TABS

enum {
    CM_NEWTAB = 1, CM_CLOSETAB, CM_DOWNLOADPAGE, CM_EXIT,
    CM_FIND, CM_ADDRESS, CM_BACK, CM_FORWARD, CM_HOME, CM_STOP, CM_RELOAD,
    CM_ZOOMIN, CM_ZOOMOUT, CM_ZOOMRESET, CM_MOBILE, CM_CLEAR, CM_ABOUT,
    CM_INETOPTS, CM_ADD_FAV, CM_EDIT_FAV,
    CM_FAV0 = 100, CM_UFAV0 = 200
};

static const struct { const char *name, *uri; } chrome_favorites[] = {
    { "The WRLD Web", "wrld://web" }, { "Wikipedia", "https://en.wikipedia.org/" },
    { "YouTube", "https://www.youtube.com/" }, { "Hacker News", "https://news.ycombinator.com/" },
    { "DuckDuckGo", "https://duckduckgo.com/" }, { "GitHub", "https://github.com/" },
    { "BBC News", "https://www.bbc.com/news" }, { "Weather", "https://wttr.in/" },
};

static menu_t wpe_menus[] = {
    { "File", {
        { "New Tab\tCtrl+T", CM_NEWTAB, 0 }, { "Close Tab\tCtrl+W", CM_CLOSETAB, 0 }, { "-", 0, 0 },
        { "Download This Page\tCtrl+S", CM_DOWNLOADPAGE, 0 }, { "-", 0, 0 }, { "Exit", CM_EXIT, 0 }, { NULL } } },
    { "Edit", { { "Find on This Page...\tCtrl+F", CM_FIND, 0 }, { NULL } } },
    { "View", {
        { "Go to Address Bar\tCtrl+L", CM_ADDRESS, 0 }, { "-", 0, 0 },
        { "Back\tAlt+Left", CM_BACK, 0 }, { "Forward\tAlt+Right", CM_FORWARD, 0 },
        { "Home Page\tAlt+Home", CM_HOME, 0 }, { "-", 0, 0 },
        { "Stop\tEsc", CM_STOP, 0 }, { "Refresh\tF5", CM_RELOAD, 0 }, { "-", 0, 0 },
        { "Zoom In\tCtrl++", CM_ZOOMIN, 0 }, { "Zoom Out\tCtrl+-", CM_ZOOMOUT, 0 },
        { "Zoom 100%\tCtrl+0", CM_ZOOMRESET, 0 }, { NULL } } },
    { "Favorites", {
        { "The WRLD Web", CM_FAV0 + 0, 0 }, { "Wikipedia", CM_FAV0 + 1, 0 }, { "YouTube", CM_FAV0 + 2, 0 },
        { "Hacker News", CM_FAV0 + 3, 0 }, { "DuckDuckGo", CM_FAV0 + 4, 0 }, { "GitHub", CM_FAV0 + 5, 0 },
        { "BBC News", CM_FAV0 + 6, 0 }, { "Weather", CM_FAV0 + 7, 0 }, { NULL } } },
    { "Tools", {
        { "Mobile view", CM_MOBILE, 0 }, { "Internet Options", CM_INETOPTS, 0 }, { "-", 0, 0 },
        { "Delete Browsing History...", CM_CLEAR, 0 }, { "About The WRLD Browser", CM_ABOUT, 0 }, { NULL } } },
    { "Help", { { "About The WRLD Browser", CM_ABOUT, 0 }, { NULL } } },
};

typedef struct wpe_chrome {
    window_t *w;
    struct wrldwin_chrome st;
    char addr[1024];
    char search[256];
    char find[256];
    int find_open;
    int find_focus;
    int focus_addr;
    int addr_id, search_id, find_id;
    int addr_was_focus;
    int url_seen;
    char url_last[1024];
    int sb_pos, sb_last_y;
    int sb_pending, sb_sent;       /* a scroll position sent to WPE and not yet reported back */
    uint32_t sb_sent_at;
    int menu_addf;                 /* menu command to send for popup context menu */
    int dlauto_pending, dlauto_want;
    uint32_t dlauto_at;
    struct wpe_chrome *next;
} wpe_chrome_t;

static wpe_chrome_t *chrome_list;
static wpe_chrome_t *popup_owner;

/* Favorites the user adds are kept in C:\WRLD\favorites.txt (shared with the classic browser):
 * one "name<TAB>url" line per entry. */
#define WPE_FAV_FILE "C:\\WRLD\\favorites.txt"
#define MAX_WPE_USER_FAVS 8
#define MAX_WPE_SHOWN_FAVS 8
static struct { char name[96], url[768]; } wpe_user_favs[MAX_WPE_USER_FAVS];
static int n_wpe_user_favs;
static bool wpe_favs_loaded;
static void wpe_fav_rebuild(void);
static void wpe_fav_load(void) {
    wpe_favs_loaded = true; n_wpe_user_favs = 0;
    uint32_t len = 0;
    uint8_t *d = vfs_read_file(WPE_FAV_FILE, &len);
    if (!d) return;
    uint32_t s = 0;
    while (s < len && n_wpe_user_favs < MAX_WPE_USER_FAVS) {
        uint32_t e = s;
        while (e < len && d[e] != '\n' && d[e] != '\r') e++;
        uint32_t a = s, b = e;
        while (a < b && (d[a] == ' ' || d[a] == '\t')) a++;
        while (b > a && (d[b - 1] == ' ' || d[b - 1] == '\t')) b--;
        if (b > a && d[a] != '#') {
            uint32_t tab = a;
            while (tab < b && d[tab] != '\t') tab++;
            if (tab < b) {
                uint32_t u = tab + 1;
                while (u < b && (d[u] == ' ' || d[u] == '\t')) u++;
                if (u < b) {
                    char *nm = wpe_user_favs[n_wpe_user_favs].name, *ur = wpe_user_favs[n_wpe_user_favs].url;
                    uint32_t nl = MIN(tab - a, (uint32_t)sizeof wpe_user_favs[0].name - 1);
                    uint32_t ul = MIN(b - u, (uint32_t)sizeof wpe_user_favs[0].url - 1);
                    for (uint32_t i = 0; i < nl; i++) nm[i] = (char)d[a + i];
                    nm[nl] = 0;
                    for (uint32_t i = 0; i < ul; i++) ur[i] = (char)d[u + i];
                    ur[ul] = 0;
                    for (char *p = nm; *p; p++) if (*p == '\r' || *p == '\n' || *p == '\t' || (unsigned char)*p < 32) *p = ' ';
                    for (char *p = ur; *p; p++) if (*p == '\r' || *p == '\n' || *p == '\t') *p = ' ';
                    if (nm[0] && ur[0]) n_wpe_user_favs++;
                }
            }
        }
        s = e;
        while (s < len && (d[s] == '\n' || d[s] == '\r')) s++;
    }
    kfree(d);
}
static void wpe_fav_save(void) {
    uint32_t cap = (uint32_t)n_wpe_user_favs * 900 + 32;
    char *out = kmalloc(cap);
    if (!out) return;
    int o = 0;
    for (int i = 0; i < n_wpe_user_favs && o + 2 < (int)cap; i++)
        o += snprintf(out + o, cap - (uint32_t)o, "%s\t%s\r\n", wpe_user_favs[i].name, wpe_user_favs[i].url);
    vfs_mkdir_p("C:\\WRLD");
    vfs_write_file(WPE_FAV_FILE, out, o);
    kfree(out);
}
static void wpe_fav_rebuild(void) {
    menu_t *m = &wpe_menus[3];
    int ni = 0;
    for (unsigned i = 0; i < ARRAY_LEN(chrome_favorites) && ni < 8; i++)
        m->items[ni++] = (menu_item_t){ chrome_favorites[i].name, CM_FAV0 + (int)i, 0 };
    for (int i = 0; i < n_wpe_user_favs && i < MAX_WPE_SHOWN_FAVS && ni < 16; i++)
        m->items[ni++] = (menu_item_t){ wpe_user_favs[i].name, CM_UFAV0 + i, 0 };
    if (ni > 0) m->items[ni++] = (menu_item_t){ "-", 0, 0 };
    if (ni < 18) m->items[ni++] = (menu_item_t){ "Add to Favorites", CM_ADD_FAV, 0 };
    if (ni < 19) m->items[ni++] = (menu_item_t){ "Edit Favorites...", CM_EDIT_FAV, 0 };
    if (ni < 20) m->items[ni] = (menu_item_t){ NULL, 0, 0 };
    for (wpe_chrome_t *c = chrome_list; c; c = c->next) {
        if (c->w && c->w->menus) { memcpy(c->w->menus, wpe_menus, sizeof wpe_menus); c->w->dirty = true; }
    }
}
static void wpe_fav_add(wpe_chrome_t *c) {
    wpe_fav_load(); wpe_fav_rebuild();              /* pick up edits made in Notepad */
    if (!c || !c->st.url[0]) { notify_balloon("The WRLD Browser", "Open a page before adding it to Favorites."); return; }
    for (int i = 0; i < n_wpe_user_favs; i++) if (!strcasecmp(wpe_user_favs[i].url, c->st.url)) {
        notify_balloon("The WRLD Browser", "This page is already in Favorites."); return;
    }
    if (n_wpe_user_favs >= MAX_WPE_USER_FAVS) {
        notify_balloon("The WRLD Browser", "Favorites is full (8 entries): edit the list to make room."); return;
    }
    char name[96];
    const char *title = "";
    int cur = c->st.curtab;
    if (cur >= 0 && cur < MAX_CTABS && c->st.tabs[cur].title[0]) title = c->st.tabs[cur].title;
    if (!*title) { const char *s = strstr(c->st.url, "://"); title = s ? s + 3 : c->st.url; }
    strlcpy(name, title, sizeof name);
    for (char *p = name; *p; p++) if (*p == '\r' || *p == '\n' || *p == '\t' || (unsigned char)*p < 32) *p = ' ';
    if (!name[0]) strlcpy(name, c->st.url, sizeof name);
    strlcpy(wpe_user_favs[n_wpe_user_favs].name, name, sizeof wpe_user_favs[n_wpe_user_favs].name);
    strlcpy(wpe_user_favs[n_wpe_user_favs].url, c->st.url, sizeof wpe_user_favs[n_wpe_user_favs].url);
    n_wpe_user_favs++;
    wpe_fav_save();
    wpe_fav_rebuild();
    char msg[160]; snprintf(msg, sizeof msg, "Added to Favorites: %s", name);
    notify_balloon("The WRLD Browser", msg);
}
static void wpe_fav_edit(void) {
    if (!vfs_resolve(WPE_FAV_FILE, NULL)) { vfs_mkdir_p("C:\\WRLD"); vfs_write_file(WPE_FAV_FILE, "", 0); }
    notepad_open(WPE_FAV_FILE);
}

static wpe_chrome_t *chrome_of(window_t *w) {
    for (wpe_chrome_t *c = chrome_list; c; c = c->next) if (c->w == w) return c;
    return NULL;
}

static void chrome_tell(const char *s) {
    if (!s) return;
    char line[1400];
    snprintf(line, sizeof line, "%s", s);
    webkit_request_line(line);
}

static void chrome_tellf(const char *fmt, ...) {
    char b[1300];
    va_list ap; va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    webkit_request_line(b);
}

static void chrome_send(wpe_chrome_t *c, const char *cmd) {
    (void)c;
    chrome_tell(cmd);
}

static const char *page_begin_text(wpe_chrome_t *c) {
    if (c->find_open) return c->find;
    return "";
}

/* Convert a key event's character (WRLD OS sends ASCII or extended key codes). */
static int key_letter(key_event_t *e) {
    int k = e->key;
    if (k >= 'A' && k <= 'Z') k += 32;
    if (k >= 'a' && k <= 'z') return k;
    if (e->ch >= 'A' && e->ch <= 'Z') return e->ch + 32;
    if (e->ch >= 'a' && e->ch <= 'z') return e->ch;
    return 0;
}

static void popup_ctx_cb(void *ctx, int id) {
    wpe_chrome_t *c = ctx;
    if (!c) return;
    switch (id) {
    case 1: chrome_tell("@back"); break;
    case 2: chrome_tell("@forward"); break;
    case 3: chrome_tell("@reload"); break;
    case 4: chrome_tell("@downloadpage"); break;
    case 5:
        if (c->st.hover_url[0]) chrome_tellf("@download:%s", c->st.hover_url);
        break;
    case 6:
        if (c->st.hover_url[0]) chrome_tellf("@newtaburl:%s", c->st.hover_url);
        break;
    case 7:
        if (c->st.hover_url[0]) clip_set_text(c->st.hover_url);
        break;
    case 8:
        if (c->st.image_url[0]) chrome_tellf("@download:%s", c->st.image_url);
        break;
    case 9:
        if (c->st.image_url[0]) clip_set_text(c->st.image_url);
        break;
    case 10:
        if (c->st.image_url[0]) chrome_tellf("@newtaburl:%s", c->st.image_url);
        break;
    }
}

static void open_page_context_menu(wpe_chrome_t *c, int x, int y) {
    menu_item_t items[20]; int n = 0;
    items[n++] = (menu_item_t){ "Back", 1, (c->st.flags & WRLDWIN_CF_CAN_BACK) ? 0 : MI_DISABLED };
    items[n++] = (menu_item_t){ "Forward", 2, (c->st.flags & WRLDWIN_CF_CAN_FWD) ? 0 : MI_DISABLED };
    items[n++] = (menu_item_t){ "Reload", 3, 0 };
    items[n++] = (menu_item_t){ "-", 0, 0 };
    if (c->st.hover_url[0]) {
        items[n++] = (menu_item_t){ "Open Link in New Tab", 6, 0 };
        items[n++] = (menu_item_t){ "Copy Link Address", 7, 0 };
        items[n++] = (menu_item_t){ "Download Linked File", 5, 0 };
        items[n++] = (menu_item_t){ "-", 0, 0 };
    }
    if (c->st.image_url[0]) {
        items[n++] = (menu_item_t){ "Download Image", 8, 0 };
        items[n++] = (menu_item_t){ "Copy Image Address", 9, 0 };
        items[n++] = (menu_item_t){ "Open Image in New Tab", 10, 0 };
        items[n++] = (menu_item_t){ "-", 0, 0 };
    }
    items[n++] = (menu_item_t){ "Download This Page", 4, 0 };
    rect_t cr = wm_client_rect(c->w);
    popup_owner = c;
    popup_menu(cr.x + x, cr.y + y, items, n, popup_ctx_cb, c);
}

static void chrome_menu_cmd(window_t *w, int id) {
    wpe_chrome_t *c = chrome_of(w);
    if (!c) return;
    switch (id) {
    case CM_NEWTAB: chrome_tell("@newtab"); break;
    case CM_CLOSETAB: chrome_tell("@closetab"); break;
    case CM_DOWNLOADPAGE: chrome_tell("@downloadpage"); break;
    case CM_EXIT: chrome_tell("@exit"); break;
    case CM_FIND: c->find_open = 1; c->find_focus = 1; chrome_tell("@findopen"); break;
    case CM_ADDRESS: c->focus_addr = 1; break;
    case CM_BACK: chrome_tell("@back"); break;
    case CM_FORWARD: chrome_tell("@forward"); break;
    case CM_HOME: chrome_tell("@home"); break;
    case CM_STOP: chrome_tell("@stop"); break;
    case CM_RELOAD: chrome_tell("@reload"); break;
    case CM_ZOOMIN: chrome_tell("@zoomin"); break;
    case CM_ZOOMOUT: chrome_tell("@zoomout"); break;
    case CM_ZOOMRESET: chrome_tell("@zoomreset"); break;
    case CM_MOBILE: chrome_tell("@mobile"); break;
    case CM_CLEAR: chrome_tell("@clear"); break;
    case CM_ABOUT: chrome_tell("@about"); break;
    case CM_INETOPTS: inetopts_open(0); break;
    case CM_ADD_FAV: wpe_fav_add(c); break;
    case CM_EDIT_FAV: wpe_fav_edit(); break;
    default:
        if (id >= CM_FAV0 && id < CM_FAV0 + (int)ARRAY_LEN(chrome_favorites))
            chrome_tellf("@load:%s", chrome_favorites[id - CM_FAV0].uri);
        else if (id >= CM_UFAV0 && id < CM_UFAV0 + n_wpe_user_favs)
            chrome_tellf("@load:%s", wpe_user_favs[id - CM_UFAV0].url);
        break;
    }
    if (c->w) { c->w->dirty = true; wm_need_redraw = true; }
    (void)chrome_send;
}

void wrldchrome_init(window_t *w) {
    if (!w) return;
    wpe_chrome_t *c = chrome_of(w);
    if (c) return;
    c = kzalloc(sizeof *c);
    if (!c) return;
    c->w = w;
    c->st.magic = WRLDWIN_CHROME_MAGIC; c->st.version = WRLDWIN_CHROME_VERSION;
    c->st.size = sizeof(c->st);
    c->st.ntabs = 1; c->st.scroll_h = 1; c->st.scroll_vis = 1;
    c->st.dl_active = c->st.dl_asking = c->st.dl_done = c->st.dl_failed = 0;
    c->st.dl_speed = 0; c->st.dl_eta = -1; c->st.dl_autoclose = 0;
    c->next = chrome_list; chrome_list = c;
    if (!wpe_favs_loaded) { wpe_fav_load(); wpe_fav_rebuild(); }
    /* reap_windows() frees w->menus with kfree, so give each window its own copy */
    menu_t *menus = kmalloc(sizeof wpe_menus);
    if (menus) { memcpy(menus, wpe_menus, sizeof wpe_menus); w->menus = menus; w->nmenus = (int)ARRAY_LEN(wpe_menus); }
    w->menu_cmd = chrome_menu_cmd;
    w->min_w = 480; w->min_h = 320;
    if (w->surf) wm_resize_client(w, w->surf->w, w->surf->h);
    w->dirty = true;
}

void wrldchrome_destroy(window_t *w) {
    wpe_chrome_t **pp = &chrome_list;
    while (*pp) {
        wpe_chrome_t *c = *pp;
        if (c->w == w) {
            *pp = c->next;
            if (popup_owner == c) popup_owner = NULL;
            kfree(c);
            return;
        }
        pp = &c->next;
    }
}

static int chrome_streq(const char *a, const char *b) {
    if (!a) a = ""; if (!b) b = "";
    return strcmp(a, b) == 0;
}

void wrldchrome_set_state(window_t *w, const void *p, int len) {
    wpe_chrome_t *c = chrome_of(w);
    if (!c || !p || len < (int)sizeof(struct wrldwin_chrome)) return;
    struct wrldwin_chrome *s = (struct wrldwin_chrome *)p;
    if (s->magic != WRLDWIN_CHROME_MAGIC || s->version != WRLDWIN_CHROME_VERSION) return;
    if (memcmp(&c->st, s, sizeof c->st) == 0) return;
    memcpy(&c->st, s, sizeof c->st);
    if (c->dlauto_pending) {
        if ((int)c->st.dl_autoclose == c->dlauto_want) c->dlauto_pending = 0;
        else if ((int32_t)(timer_ticks() - c->dlauto_at) < 1200) c->st.dl_autoclose = (uint32_t)c->dlauto_want;
        else c->dlauto_pending = 0;
    }
    c->st.url[sizeof c->st.url - 1] = 0;
    c->st.status[sizeof c->st.status - 1] = 0;
    c->st.hover_url[sizeof c->st.hover_url - 1] = 0;
    c->st.title[sizeof c->st.title - 1] = 0;
    c->st.dl_name[sizeof c->st.dl_name - 1] = 0;
    c->st.dl_host[sizeof c->st.dl_host - 1] = 0;
    c->st.dl_type[sizeof c->st.dl_type - 1] = 0;
    c->st.dl_dest[sizeof c->st.dl_dest - 1] = 0;
    c->st.dl_error[sizeof c->st.dl_error - 1] = 0;
    c->st.find_status[sizeof c->st.find_status - 1] = 0;
    c->st.image_url[sizeof c->st.image_url - 1] = 0;
    for (int i = 0; i < MAX_CTABS; i++) c->st.tabs[i].title[sizeof c->st.tabs[i].title - 1] = 0;
    if (c->st.ntabs < 0) c->st.ntabs = 0;
    if (c->st.ntabs > MAX_CTABS) c->st.ntabs = MAX_CTABS;
    if (c->st.curtab < 0) c->st.curtab = 0;
    if (c->st.curtab >= c->st.ntabs && c->st.ntabs > 0) c->st.curtab = c->st.ntabs - 1;
    if (!c->url_seen || !chrome_streq(c->url_last, c->st.url)) {
        strlcpy(c->url_last, c->st.url, sizeof c->url_last);
        c->url_seen = 1;
        if (!c->addr_was_focus) strlcpy(c->addr, c->st.url, sizeof c->addr);
    }
    if (w) w->dirty = true;
}

static void paint_button_icon(window_t *w, rect_t r, int icon, const char *label, bool enabled, bool *clicked) {
    char text[64]; strlcpy(text, label ? label : "", sizeof text);
    bool click = ui_button_ex(w, r, text, enabled, false);
    int isz = 16;
    int tx = r.x + (r.w - isz) / 2, ty = r.y + (r.h - isz) / 2;
    if (enabled) draw_icon(w->surf, icon, isz, tx, ty);
    else draw_icon_alpha(w->surf, icon, isz, tx, ty, 110);
    if (clicked) *clicked = click;
}

static void chrome_send_scroll(wpe_chrome_t *c, int y) {
    if (!c) return;
    int vis = MAX(1, c->st.scroll_vis), total = MAX(vis, c->st.scroll_h);
    int maxp = MAX(0, total - vis);
    if (y < 0) y = 0;
    if (y > maxp) y = maxp;
    c->sb_pos = y; c->sb_last_y = y;
    c->sb_sent = y; c->sb_pending = 1; c->sb_sent_at = timer_ticks();
    if (c->w) c->w->dirty = true;
    chrome_tellf("@scroll:%d", y);
}

static void paint_download_dialog(wpe_chrome_t *c) {
    window_t *w = c->w; canvas_t *cv = w->surf;
    int W = cv->w, H = cv->h;
    struct wrldwin_chrome *s = &c->st;
    blend_rect(cv, 0, 0, W, H, BLACK, 80);
    int bw = MIN(470, W - 40), bh = 290;
    rect_t b = R((W - bw) / 2, MAX(30, (H - bh) / 2), bw, bh);
    fill_rect(cv, b.x, b.y, b.w, b.h, T.window_bg);
    draw_rect(cv, b.x, b.y, b.w, b.h, T.face_dark);
    draw_rect(cv, b.x + 1, b.y + 1, b.w - 2, b.h - 2, T.face_light);
    fill_rect(cv, b.x + 2, b.y + 2, b.w - 4, 28, T.face);
    hline(cv, b.x + 2, b.y + 31, b.w - 4, T.face_dark);
    const char *title = s->dl_asking ? "File Download - Security Warning" : s->dl_done ? "Download complete" : s->dl_failed ? "Download failed" : "File Download";
    draw_text(cv, FONT_UI_BOLD, b.x + 14, b.y + 9, title, T.text);
    const char *sub = s->dl_asking ? "Do you want to run or save this file?" : s->dl_name;
    draw_text_ellipsis(cv, FONT_UI_BOLD, b.x + 16, b.y + 46, b.w - 32, sub, T.text);
    if (s->dl_asking || s->dl_done || s->dl_failed) {
        draw_text(cv, FONT_UI, b.x + 16, b.y + 70, "Name:", T.gray_text);
        draw_text_ellipsis(cv, FONT_UI, b.x + 92, b.y + 70, b.w - 108, s->dl_name, T.text);
        draw_text(cv, FONT_UI, b.x + 16, b.y + 88, "Type:", T.gray_text);
        char tl[192];
        if (s->dl_size) snprintf(tl, sizeof tl, "%s, %llu KB", s->dl_type[0] ? s->dl_type : "File", (unsigned long long)((s->dl_size + 1023) / 1024));
        else strlcpy(tl, s->dl_type[0] ? s->dl_type : "File", sizeof tl);
        draw_text_ellipsis(cv, FONT_UI, b.x + 92, b.y + 88, b.w - 108, tl, T.text);
        draw_text(cv, FONT_UI, b.x + 16, b.y + 106, "From:", T.gray_text);
        draw_text_ellipsis(cv, FONT_UI, b.x + 92, b.y + 106, b.w - 108, s->dl_host, T.text);
    }
    if (s->dl_asking) {
        draw_text_wrapped(cv, FONT_UI, b.x + 16, b.y + 132, b.w - 32,
            "While files from the Internet can be useful, this file type can potentially harm your computer. If you do not trust the source, do not run or save this software.", T.text, 2);
        draw_text(cv, FONT_UI, b.x + 16, b.y + 174, "Only run files from sites you trust.", T.gray_text);
    } else {
        rect_t bar = R(b.x + 16, b.y + 126, b.w - 32, 20);
        draw_progress(cv, bar, (int)s->dl_pct);
        char line[192];
        if (s->dl_failed) strlcpy(line, s->dl_error[0] ? s->dl_error : "The download could not be completed.", sizeof line);
        else if (s->dl_done) strlcpy(line, "Download complete.", sizeof line);
        else if (s->dl_size) snprintf(line, sizeof line, "%llu KB of %llu KB copied (%u%%)",
                      (unsigned long long)(s->dl_got / 1024), (unsigned long long)(s->dl_size / 1024), s->dl_pct);
        else snprintf(line, sizeof line, "%llu KB copied (%u%%)",
                      (unsigned long long)(s->dl_got / 1024), s->dl_pct);
        draw_text_ellipsis(cv, FONT_UI, b.x + 16, b.y + 156, b.w - 32, line, T.text);
        if (!s->dl_done && !s->dl_failed) {
            char sp[160];
            if (s->dl_speed > 0) {
                unsigned long long kbs = ((unsigned long long)s->dl_speed + 512) / 1024;
                if (!kbs) kbs = 1;
                if (s->dl_eta > 0) snprintf(sp, sizeof sp, "%llu KB/s - %d seconds remaining", kbs, (int)s->dl_eta);
                else if (s->dl_eta == 0) snprintf(sp, sizeof sp, "%llu KB/s - less than 1 second remaining", kbs);
                else snprintf(sp, sizeof sp, "%llu KB/s - calculating time remaining", kbs);
            } else strlcpy(sp, "Calculating transfer speed...", sizeof sp);
            draw_text_ellipsis(cv, FONT_UI, b.x + 16, b.y + 174, b.w - 32, sp, T.text);
        }
        draw_text_ellipsis(cv, FONT_UI, b.x + 16, b.y + 192, b.w - 32, s->dl_dest, T.gray_text);
    }
    if (!s->dl_done && !s->dl_failed) {
        bool auto_old = s->dl_autoclose != 0;
        bool auto_new = auto_old;
        if (ui_checkbox(w, b.x + 16, b.y + 214, "Close this dialog box when download completes", &auto_new) && auto_new != auto_old) {
            s->dl_autoclose = auto_new ? 1u : 0u;
            c->dlauto_pending = 1; c->dlauto_want = auto_new ? 1 : 0; c->dlauto_at = timer_ticks();
            chrome_tell(auto_new ? "@dlautoclose:1" : "@dlautoclose:0");
        }
    }
    int by = b.y + b.h - 38, bx = b.x + b.w - 92 * 3;
    if (s->dl_asking) {
        if (ui_button_ex(w, R(bx, by, 82, 25), "Run", true, false)) chrome_tell("@dl:1");
        if (ui_button_ex(w, R(bx + 92, by, 82, 25), "Save", true, false)) chrome_tell("@dl:2");
        if (ui_button_ex(w, R(bx + 184, by, 82, 25), "Cancel", true, false)) chrome_tell("@dl:0");
    } else if (!s->dl_done && !s->dl_failed) {
        if (ui_button_ex(w, R(bx + 184, by, 82, 25), "Cancel", true, false)) chrome_tell("@dl:0");
    } else {
        if (ui_button_ex(w, R(bx, by, 82, 25), s->dl_failed ? "Close" : "Open", !s->dl_failed, false)) chrome_tell(s->dl_done ? "@dlopen" : "@dlclose");
        if (s->dl_done && ui_button_ex(w, R(bx + 92, by, 82, 25), "Open Folder", true, false)) chrome_tell("@dlfolder");
        if (ui_button_ex(w, R(bx + 184, by, 82, 25), "Close", true, false)) chrome_tell("@dlclose");
    }
}

void wrldchrome_paint(window_t *w) {
    wpe_chrome_t *c = chrome_of(w);
    if (!c || !w || !w->surf) return;
    canvas_t *cv = w->surf;
    int W = cv->w, H = cv->h;
    if (W < 80 || H < 80) return;
    struct wrldwin_chrome *s = &c->st;
    uint32_t edge = T.face_dark, panelc = T.face;
    /* toolbar row */
    fill_rect(cv, 0, 0, W, TOP_H, panelc);
    hline(cv, 0, TOP_H - 1, W, edge);
    int x = 4, y = 4, bh = 26;
    bool click;
    bool can_back = (s->flags & WRLDWIN_CF_CAN_BACK) != 0;
    bool can_fwd = (s->flags & WRLDWIN_CF_CAN_FWD) != 0;
    if (!s->dl_active) {
        paint_button_icon(w, R(x, y, 30, bh), ICON_BACK, "", can_back, &click); if (click && can_back) chrome_tell("@back"); x += 32;
        paint_button_icon(w, R(x, y, 30, bh), ICON_FORWARD, "", can_fwd, &click); if (click && can_fwd) chrome_tell("@forward"); x += 32;
        paint_button_icon(w, R(x, y, 30, bh), ICON_HOME, "", true, &click); if (click) chrome_tell("@home"); x += 32;
        paint_button_icon(w, R(x, y, 30, bh), ICON_REFRESH, "", true, &click); if (click) chrome_tell("@reload"); x += 32;
        paint_button_icon(w, R(x, y, 30, bh), ICON_STOP, "", (s->flags & WRLDWIN_CF_LOADING) != 0, &click); if (click) chrome_tell("@stop"); x += 34;
    } else x += 162;
    int search_w = MIN(230, MAX(140, W / 4));
    int addr_x = x, addr_w = MAX(120, W - addr_x - search_w - 46);
    rect_t ab = R(addr_x, y, addr_w, bh);
    draw_sunken_box(cv, ab, T.window_bg);
    bool secure = (s->flags & WRLDWIN_CF_SECURE) != 0;
    draw_icon(cv, secure ? ICON_LOCK : ICON_FILE, 16, ab.x + 4, ab.y + (ab.h - 16) / 2);
    rect_t at = R(ab.x + 24, ab.y + 1, ab.w - 27, ab.h - 2);
    c->addr_id = w->ui.next_id + 1;
    if (c->focus_addr) { w->ui.focus = c->addr_id; c->focus_addr = 0; ui_textbox_select_all(w); c->addr_was_focus = 1; }
    bool addr_focus = false;
    if (!s->dl_active) {
        bool enter = ui_textbox_ex(w, at, c->addr, sizeof c->addr, true, T.text, &addr_focus);
        if (addr_focus && !c->addr_was_focus) { ui_textbox_select_all(w); c->addr_was_focus = 1; }
        if (!addr_focus && c->addr_was_focus) { c->addr_was_focus = 0; strlcpy(c->addr, s->url, sizeof c->addr); }
        if (enter) {
            chrome_tellf("@navigate:%s", c->addr);
            w->ui.focus = 0; c->addr_was_focus = 0;
        }
    } else {
        draw_text_ellipsis(cv, FONT_UI, at.x + 4, at.y + (at.h - font_height(FONT_UI)) / 2, at.w - 8, c->addr, T.text);
    }
    if (s->flags & WRLDWIN_CF_LOADING) {
        int pw = (int)(s->dl_pct); (void)pw;
        draw_progress(cv, R(ab.x + 2, ab.y + ab.h - 4, ab.w - 4, 4), 50);
    }
    int sx = W - search_w - 4;
    rect_t sb = R(sx, y, search_w, bh);
    draw_sunken_box(cv, sb, T.window_bg);
    c->search_id = w->ui.next_id + 1;
    bool sfoc = false;
    if (!s->dl_active) {
        bool enter = ui_textbox_ex(w, R(sb.x + 2, sb.y + 1, sb.w - 30, sb.h - 2), c->search, sizeof c->search, true, T.text, &sfoc);
        if (!c->search[0] && !sfoc) draw_text(cv, FONT_UI, sb.x + 5, sb.y + (sb.h - font_height(FONT_UI)) / 2, "The WRLD Web", T.gray_text);
        bool sclick = false;
        paint_button_icon(w, R(sb.x + sb.w - 26, sb.y + 1, 24, sb.h - 2), ICON_SEARCH, "", true, &sclick);
        if ((enter || sclick) && c->search[0]) chrome_tellf("@search:%s", c->search);
    } else draw_text_ellipsis(cv, FONT_UI, sb.x + 4, sb.y + (sb.h - font_height(FONT_UI)) / 2, sb.w - 8, c->search, T.text);

    /* tab row */
    int ty0 = TOOLBAR_H, th = TABS_H;
    fill_rect(cv, 0, ty0, W, th, T.window_bg);
    hline(cv, 0, ty0 + th - 1, W, edge);
    int nt = s->ntabs; if (nt > MAX_CTABS) nt = MAX_CTABS; if (nt < 0) nt = 0;
    int ntw = nt > 0 ? MIN(190, MAX(72, (W - 100) / nt)) : 150;
    int tx = 4;
    for (int i = 0; i < nt; i++) {
        rect_t tr = R(tx, ty0 + 4, ntw - 2, th - 6);
        bool active = i == s->curtab;
        bool hot = ui_hover(w, tr);
        draw_tab(cv, tr, "", active, hot);
        draw_icon(cv, (s->tabs[i].flags & WRLDWIN_CF_LOADING) ? ICON_REFRESH : ICON_BROWSER, 16, tr.x + 4, tr.y + (tr.h - 16) / 2);
        draw_text_ellipsis(cv, FONT_UI, tr.x + 24, tr.y + (tr.h - font_height(FONT_UI)) / 2, tr.w - 46, s->tabs[i].title[0] ? s->tabs[i].title : "New Tab", T.text);
        if (!s->dl_active) {
            if (ui_click_area(w, R(tr.x, tr.y, tr.w - 20, tr.h))) chrome_tellf("@tab:%d", i);
            if (ui_click_area(w, R(tr.x + tr.w - 20, tr.y + 2, 18, tr.h - 4))) chrome_tellf("@closetab:%d", i);
        }
        draw_icon_alpha(cv, ICON_STOP, 12, tr.x + tr.w - 17, tr.y + (tr.h - 12) / 2, 150);
        tx += ntw;
    }
    if (!s->dl_active && tx + 44 < W) {
        if (ui_button_ex(w, R(tx + 2, ty0 + 5, 34, th - 9), "+", true, false)) chrome_tell("@newtab");
    }

    /* find bar */
    int page_y = TOP_H;
    if (c->find_open) {
        int fy = TOP_H;
        fill_rect(cv, 0, fy, W, FIND_H, panelc);
        hline(cv, 0, fy + FIND_H - 1, W, edge);
        draw_icon(cv, ICON_SEARCH, 16, 6, fy + (FIND_H - 16) / 2);
        draw_text(cv, FONT_UI, 28, fy + (FIND_H - font_height(FONT_UI)) / 2, "Find:", T.text);
        rect_t ft = R(68, fy + 3, MIN(280, MAX(90, W - 68 - 320)), FIND_H - 6);
        c->find_id = w->ui.next_id + 1;
        bool ff = false;
        if (!s->dl_active) {
            bool enter = ui_textbox_ex(w, ft, c->find, sizeof c->find, false, T.text, &ff);
            if (c->find_focus) { w->ui.focus = c->find_id; c->find_focus = 0; ff = true; }
            if (enter) { chrome_tellf("@find:%s", c->find); w->ui.focus = c->find_id; }
            int bx = ft.x + ft.w + 8;
            if (ui_button_ex(w, R(bx, fy + 3, 70, FIND_H - 6), "Previous", true, false)) {
                chrome_tell("@findprev");
                c->find_focus = 1; w->ui.focus = c->find_id;
            }
            if (ui_button_ex(w, R(bx + 76, fy + 3, 50, FIND_H - 6), "Next", true, false)) {
                chrome_tell("@findnext");
                c->find_focus = 1; w->ui.focus = c->find_id;
            }
            if (ui_button_ex(w, R(bx + 132, fy + 3, 54, FIND_H - 6), "Close", true, false)) { c->find_open = 0; chrome_tell("@findclose"); }
            if (s->find_status[0]) {
                int stx = bx + 132 + 54 + 10;
                int stw = W - stx - 8;
                if (stw > 30) draw_text_ellipsis(cv, FONT_UI, stx, fy + (FIND_H - font_height(FONT_UI)) / 2, stw, s->find_status, T.gray_text);
            }
        }
        page_y += FIND_H;
    }

    /* unresponsive page bar: Wait keeps waiting, Reload page restarts the web process */
    if (s->flags & WRLDWIN_CF_UNRESPONSIVE) {
        int uh = 32;
        fill_rect(cv, 0, page_y, W, uh, T.face);
        hline(cv, 0, page_y + uh - 1, W, edge);
        draw_text_ellipsis(cv, FONT_UI_BOLD, 8, page_y + (uh - font_height(FONT_UI_BOLD)) / 2, MAX(40, W - 200), "The page is not responding.", T.text);
        int bx = W - 174;
        if (ui_button_ex(w, R(bx, page_y + 4, 52, uh - 8), "Wait", true, false)) chrome_tell("@wait");
        if (ui_button_ex(w, R(bx + 58, page_y + 4, 112, uh - 8), "Reload page", true, false)) {
            chrome_tell("@reloadpage");
            c->st.flags &= ~WRLDWIN_CF_UNRESPONSIVE;
        }
        page_y += uh;
    }

    /* page area background and native scrollbar */
    int page_h = MAX(1, H - page_y - STATUS_H);
    rect_t sb_r = R(W - SB_W, page_y, SB_W, page_h);
    int vis = MAX(1, s->scroll_vis), total = MAX(vis, s->scroll_h);
    int maxp = MAX(0, total - vis);
    int state_pos = CLAMP(s->scroll_y, 0, maxp);
    if (c->sb_pending) {
        int want = CLAMP(c->sb_sent, 0, maxp);
        if (ABSDIFF(state_pos, want) <= 2 || (int32_t)(timer_ticks() - c->sb_sent_at) > 1500) c->sb_pending = 0;
        else state_pos = want;              /* keep showing the requested place until WPE confirms */
    }
    if (state_pos != c->sb_last_y) { c->sb_pos = state_pos; c->sb_last_y = state_pos; }
    int spos = CLAMP(c->sb_pos, 0, maxp);
    if (!s->dl_active && ui_vscroll_jump(w, sb_r, &spos, total, vis)) {
        chrome_send_scroll(c, spos);
    } else draw_scrollbar(cv, sb_r, total, vis, spos, true);

    /* status bar */
    int sy = H - STATUS_H;
    fill_rect(cv, 0, sy, W, STATUS_H, panelc);
    hline(cv, 0, sy, W, edge);
    const char *status = s->status[0] ? s->status : "Done";
    bool local = (s->flags & WRLDWIN_CF_LOCAL) != 0;
    int zone_x = W - 156;
    draw_text_ellipsis(cv, FONT_UI, 6, sy + (STATUS_H - font_height(FONT_UI)) / 2, MAX(20, zone_x - 12), status, T.text);
    vline(cv, zone_x - 6, sy + 3, STATUS_H - 6, edge);
    int zi = secure ? ICON_LOCK : local ? ICON_COMPUTER : ICON_BROWSER;
    draw_icon(cv, zi, 16, zone_x, sy + (STATUS_H - 16) / 2);
    draw_text_ellipsis(cv, FONT_UI, zone_x + 20, sy + (STATUS_H - font_height(FONT_UI)) / 2,
                       MAX(20, W - zone_x - 96), local ? "Local computer" : ((s->flags & WRLDWIN_CF_OFFLINE) ? "Internet (offline)" : "Internet"), T.text);
    if (s->flags & WRLDWIN_CF_MOBILE)
        draw_text(cv, FONT_UI_BOLD, W - 90, sy + (STATUS_H - font_height(FONT_UI)) / 2, "Mobile", T.text);
    char zm[24]; snprintf(zm, sizeof zm, "%d%%", s->zoom > 0 ? s->zoom : 100);
    draw_text_ellipsis(cv, FONT_UI, W - 46, sy + (STATUS_H - font_height(FONT_UI)) / 2, 42, zm, T.text);

    if (s->dl_active) paint_download_dialog(c);
}

int wrldchrome_mouse(window_t *w, int type, int x, int y, int btn) {
    wpe_chrome_t *c = chrome_of(w);
    if (!c) return 1;
    if (c->st.dl_active) return 0;
    /* a click leaves the address/search/find box; the paint that follows focuses a box that was clicked */
    if (type == ME_DOWN) w->ui.focus = 0;
    int page_y = TOP_H + (c->find_open ? FIND_H : 0) + ((c->st.flags & WRLDWIN_CF_UNRESPONSIVE) ? 32 : 0);
    int page_h = w->surf ? w->surf->h - page_y - STATUS_H : 0;
    bool in_page = x >= 0 && x < w->surf->w - SB_W && y >= page_y && y < page_y + page_h;
    if (type == ME_MOVE) return in_page;
    if (type == ME_DOWN) {
        if (!in_page) return 0;
        if (btn == MB_RIGHT) { open_page_context_menu(c, x, y); return 0; }
        return 1;
    }
    if (type == ME_WHEEL) {
        if (!in_page && x >= w->surf->w - SB_W && x < w->surf->w && y >= page_y && y < page_y + page_h) {
            int vis = MAX(1, c->st.scroll_vis), total = MAX(vis, c->st.scroll_h);
            int maxp = MAX(0, total - vis);
            int base = c->sb_pending ? c->sb_sent : CLAMP(c->st.scroll_y, 0, maxp);
            int ny = CLAMP(base + btn * 64, 0, maxp);
            if (ny != base) chrome_send_scroll(c, ny);
            return 0;
        }
        return in_page;
    }
    if (type == ME_UP || type == ME_DBLCLICK) return in_page;
    if (type == ME_LEAVE) return 1;
    return in_page;
}

int wrldchrome_key(window_t *w, key_event_t *e) {
    wpe_chrome_t *c = chrome_of(w);
    if (!c || !e) return 0;
    if (!e->pressed) return w && w->ui.focus ? 1 : 0;
    if (c->st.dl_active) return 1;
    bool ctrl = (e->mods & MOD_CTRL) != 0;
    bool alt = (e->mods & MOD_ALT) != 0;
    int k = key_letter(e);
    if (ctrl) {
        if (k == 't') { chrome_tell("@newtab"); return 1; }
        if (k == 'w') { chrome_tell("@closetab"); return 1; }
        if (k == 'l') { if (c->addr_id) w->ui.focus = c->addr_id; ui_textbox_select_all(w); return 1; }
        if (k == 'f') { c->find_open = 1; c->find_focus = 1; chrome_tell("@findopen"); return 1; }
        if (k == 's') { chrome_tell("@downloadpage"); return 1; }
        if (e->key == '+' || e->key == '=' || e->ch == '+' || e->ch == '=') { chrome_tell("@zoomin"); return 1; }
        if (e->key == '-' || e->key == '_' || e->ch == '-' || e->ch == '_') { chrome_tell("@zoomout"); return 1; }
        if (e->key == '0' || e->ch == '0') { chrome_tell("@zoomreset"); return 1; }
        if ((e->key >= '1' && e->key <= '9') || (e->ch >= '1' && e->ch <= '9')) {
            int n = ((e->key >= '1' && e->key <= '9') ? e->key : e->ch) - '1';
            chrome_tellf("@tab:%d", n);
            return 1;
        }
        if (e->key == KEY_TAB) { chrome_tell((e->mods & MOD_SHIFT) ? "@prevtab" : "@nexttab"); return 1; }
        if (w && w->ui.focus) return 1;
        /* Let the page do its own editing shortcuts (copy, cut, paste, select all, undo). */
        return 0;
    }
    if (alt) {
        if (e->key == KEY_LEFT) { chrome_tell("@back"); return 1; }
        if (e->key == KEY_RIGHT) { chrome_tell("@forward"); return 1; }
        if (e->key == KEY_HOME) { chrome_tell("@home"); return 1; }
        if (w && w->ui.focus) return 1;
        return 0;                                  /* leave page-specific Alt shortcuts to the page */
    }
    if (e->key == KEY_F5) { chrome_tell("@reload"); return 1; }
    if (e->key == KEY_ESC) {
        if (c->find_open) { c->find_open = 0; chrome_tell("@findclose"); return 1; }
        if (c->st.flags & WRLDWIN_CF_LOADING) { chrome_tell("@stop"); return 1; }
        if (w && w->ui.focus) return 1;
        return 0;                                  /* pages use Escape to close menus and dialogs */
    }
    if (w && w->ui.focus) return 1;
    /* Keyboard scrolling of the page: arrows, Page Up/Down, Home/End, Space and Shift+Space.
     * A focused form control on the page keeps its own keys, and keys are left to the page
     * when it has nothing to scroll. */
    if (!(c->st.flags & WRLDWIN_CF_PAGE_INPUT)) {
        int vis = MAX(1, c->st.scroll_vis), total = MAX(vis, c->st.scroll_h);
        int maxp = MAX(0, total - vis);
        if (maxp > 0) {
            int line = MAX(24, vis / 12), page = MAX(line, vis - line);
            int y = CLAMP(c->sb_pending ? c->sb_sent : c->st.scroll_y, 0, maxp);
            int ny = -1;
            if (e->key == KEY_UP) ny = y - line;
            else if (e->key == KEY_DOWN) ny = y + line;
            else if (e->key == KEY_PGUP) ny = y - page;
            else if (e->key == KEY_PGDN) ny = y + page;
            else if (e->key == KEY_HOME) ny = 0;
            else if (e->key == KEY_END) ny = maxp;
            else if (e->key == ' ' || e->ch == ' ') ny = (e->mods & MOD_SHIFT) ? y - page : y + page;
            if (ny >= 0) {
                ny = CLAMP(ny, 0, maxp);
                if (ny != y || !c->sb_pending) chrome_send_scroll(c, ny);
                return 1;
            }
        }
    }
    return 0;
}

/* Called by Rust before painting when the Linux window is created. */
