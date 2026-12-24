/* The WRLD Browser on WPE WebKit 2.54, with no GTK or Wayland client stack.
 * WPE renders each tab into shared memory through its headless WPEPlatform.
 * The OS draws the browser controls, icons, menu bar, scroll bar and download
 * dialog (src/apps/wpechrome.c); this process only supplies the page pixels,
 * state and WebKit commands. Internet Options, the WRLD Web search page and
 * the content blocker are shared with the old GTK frontend. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>
#include <wpe/headless/wpe-headless.h>
#include <jsc/jsc.h>
#include "../linux-gnome/wrldwin.h"
#include "wrldweb-home.h"

#define APP_NAME "The WRLD Browser"
#define HOME_URI "wrld:home"
#define HOME() (home_uri ? home_uri : HOME_URI)
#define SEARCH_URI "wrld://web?q="
#define LOG_PATH "/mnt/c/WRLD/Temp/wrldweb.log"        /* what WebKit and its children write */
#define MAX_TABS 16
#define TOP_H    WRLDWIN_CHROME_TOP
#define FIND_H   WRLDWIN_CHROME_FIND
#define STATUS_H WRLDWIN_CHROME_STATUS
#define SB_W     WRLDWIN_CHROME_SB
#define MAX_DL 8

typedef struct { int x, y, w, h; } rect;
static int inside(rect r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }
static rect R(int x, int y, int w, int h) { rect r = { x, y, w, h }; return r; }

typedef struct {
    WebKitWebView *view;
    WPEView *wpe;
    uint32_t *pixels;
    int pw, ph;
    gboolean responsive;
    gboolean mobile;             /* this tab is laid out as a phone page */
    int vw, vh;                  /* logical WPE view size (CSS pixels when mobile) */
} tab_t;

static int winfd = -1, W = 960, H = 660, running = 1, dirty = 1;
static uint32_t *winpx;
static size_t map_len;
static gboolean win_live;        /* the current tab's latest frame is already in winpx */
static int win_live_w, win_live_h, win_live_cy;   /* where that frame sits in winpx */
static WPEDisplay *display;
static WebKitNetworkSession *session;
static WebKitSettings *wsettings;
static WebKitWebContext *wctx;
static tab_t tabs[MAX_TABS];
static int ntabs, curtab = -1, shutting_down;
static char status_text[512] = "Done";
static char find_text[256];
static char find_status[128];
static char hover_url[1024];
static char image_url[1024];
static int scroll_y, scroll_h, scroll_vis;
static int page_input;                       /* the page has a focused form control that keeps arrow/space keys */
static char *downloads_dir;
static const char *request_file;
static char *home_uri;

/* Phone versions. YouTube, Facebook and the rest send a far lighter page to a phone than to a
 * desktop browser, and that page is the one this engine can keep up with. Internet Options can
 * enable it for the sites below; Tools > Mobile view switches any site on or off and remembers
 * that host. Mobile mode only asks for the phone version and supplies touch/viewport hints;
 * the viewport keeps the normal 1:1 desktop size, so pages are never auto-zoomed. */
#define MOBILE_UA "Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Mobile Safari/537.36"
static const char *mobile_hosts[] = { "youtube.com", "youtu.be", "facebook.com", "fb.com", "messenger.com",
    "instagram.com", "twitter.com", "x.com", "tiktok.com", "douyin.com", "reddit.com", "pinterest.com",
    "linkedin.com", "weibo.com", "bilibili.com", "tumblr.com", "snapchat.com", "whatsapp.com", "quora.com",
    "google.com", "amazon.com", "ebay.com", "twitch.tv", "spotify.com", "discord.com", "netflix.com", NULL };
static char *default_ua;                       /* what WebKit says about itself */
static gboolean mobile_opt = FALSE;            /* opt-in phone layouts; pages open at actual size by default */
static char *forced[16]; static int nforced;   /* hosts switched on by hand, as bare host names */
static char *blocked[16]; static int nblocked; /* hosts switched off by hand (even if in the list above) */
static gboolean cli_proxy;
static gboolean no_supported_nic;              /* the kernel found no driver for the network hardware */
static int find_open;
static int pointer_x = -1, pointer_y = -1;
static gboolean page_pressed;
static guint page_button;
static uint32_t last_button_time;
static int last_button = -1, press_count;


static WebKitWebView *current(void) { return curtab >= 0 && curtab < ntabs ? tabs[curtab].view : NULL; }
static WPEView *current_wpe(void) { return curtab >= 0 && curtab < ntabs ? tabs[curtab].wpe : NULL; }
static int content_y(void) { return TOP_H + (find_open ? FIND_H : 0); }
static int content_h(void) { return H - content_y() - STATUS_H; }
static uint32_t monotonic_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
static void invalidate(void) { dirty = 1; }
static void chrome_sync(void);
static void set_status(const char *s) { snprintf(status_text, sizeof status_text, "%s", s && *s ? s : "Done"); invalidate(); chrome_sync(); }

static WebKitWebView *new_tab(const char *uri, WebKitWebView *related, gboolean show);
static void close_tab(WebKitWebView *v);
static void resize_views(void);
static void snapshot_win_to_tab(tab_t *t);
static gboolean wants_mobile(const char *uri);

/* ---------------- phone versions ---------------- */
/* the host of an address, in a buffer that lasts until the next call */
static const char *uri_host(const char *uri) {
    static char buf[256];
    buf[0] = 0;
    GUri *u = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, NULL) : NULL;
    const char *h = u ? g_uri_get_host(u) : NULL;
    if (h) g_strlcpy(buf, h, sizeof buf);
    if (u) g_uri_unref(u);
    return buf;
}
/* the domain itself, or a subdomain of it */
static gboolean host_matches(const char *host, const char *const *list) {
    if (!host || !*host) return FALSE;
    size_t hl = strlen(host);
    for (int i = 0; list[i]; i++) {
        size_t l = strlen(list[i]);
        if (hl >= l && !g_ascii_strcasecmp(host + hl - l, list[i]) && (hl == l || host[hl - l - 1] == '.'))
            return TRUE;
    }
    return FALSE;
}
/* Bare site name for a manual Mobile view choice: www./m./mobile. variants share one rule. */
static char *host_key(const char *host) {
    char *low = g_ascii_strdown(host ? host : "", -1), *key;
    if (g_str_has_prefix(low, "www.")) key = g_strdup(low + 4);
    else if (g_str_has_prefix(low, "m.")) key = g_strdup(low + 2);
    else if (g_str_has_prefix(low, "mobile.")) key = g_strdup(low + 7);
    else key = g_strdup(low);
    g_free(low);
    return key;
}
static gboolean rule_matches_host(const char *rule, const char *host) {
    if (!rule || !host || !*rule || !*host) return FALSE;
    size_t hl = strlen(host), l = strlen(rule);
    return hl >= l && !g_ascii_strcasecmp(host + hl - l, rule) && (hl == l || host[hl - l - 1] == '.');
}
static gboolean host_in_rules(const char *host, char **rules, int n) {
    for (int i = 0; i < n; i++) if (rule_matches_host(rules[i], host)) return TRUE;
    return FALSE;
}
static void remove_rule(char **rules, int *n, const char *host) {
    char *key = host_key(host);
    for (int i = 0; i < *n; ) {
        if (!g_ascii_strcasecmp(rules[i], key)) { g_free(rules[i]); rules[i] = rules[--*n]; rules[*n] = NULL; }
        else i++;
    }
    g_free(key);
}
static gboolean add_rule(char **rules, int *n, int cap, const char *host) {
    char *key = host_key(host);
    for (int i = 0; i < *n; i++) if (!g_ascii_strcasecmp(rules[i], key)) { g_free(key); return TRUE; }
    if (*n >= cap) { g_free(key); return FALSE; }
    rules[(*n)++] = key;
    return TRUE;
}
static gboolean wants_mobile_host(const char *host) {
    if (!host || !*host) return FALSE;
    if (host_in_rules(host, blocked, nblocked)) return FALSE;
    return host_in_rules(host, forced, nforced) || (mobile_opt && host_matches(host, mobile_hosts));
}
static gboolean wants_mobile(const char *uri) {
    return wants_mobile_host(uri_host(uri));
}
/* Avoid redirect races on the mobile sites. Some still have a phone hostname; the others have
   one responsive site, so only remove their bare-domain redirect and keep using the phone UA.
   Facebook is deliberately absent: its mobile redirect generates a required wtsid parameter.
   Twitter/X already serve the responsive site without a redirect, and short links need theirs. */
static const struct { const char *from, *to; } mobile_endpoints[] = {
    { "youtube.com", "m.youtube.com" }, { "www.youtube.com", "m.youtube.com" },
    { "messenger.com", "www.messenger.com" }, { "instagram.com", "www.instagram.com" },
    { "tiktok.com", "www.tiktok.com" }, { "douyin.com", "www.douyin.com" },
    { "reddit.com", "www.reddit.com" }, { "pinterest.com", "www.pinterest.com" },
    { "linkedin.com", "www.linkedin.com" },
    { "weibo.com", "m.weibo.cn" }, { "www.weibo.com", "m.weibo.cn" },
    { "bilibili.com", "m.bilibili.com" }, { "www.bilibili.com", "m.bilibili.com" },
    { "tumblr.com", "www.tumblr.com" }, { "snapchat.com", "www.snapchat.com" },
    { "whatsapp.com", "www.whatsapp.com" }, { "quora.com", "www.quora.com" },
    { NULL, NULL }
};
static char *direct_mobile_navigation(const char *uri) {
    if (!uri || !wants_mobile(uri)) return NULL;
    GUri *u = g_uri_parse(uri, G_URI_FLAGS_NONE, NULL);
    const char *host = u ? g_uri_get_host(u) : NULL, *endpoint = NULL;
    for (int i = 0; host && mobile_endpoints[i].from; i++)
        if (!g_ascii_strcasecmp(host, mobile_endpoints[i].from)) { endpoint = mobile_endpoints[i].to; break; }
    if (!endpoint) {
        if (u) g_uri_unref(u);
        return NULL;
    }
    const char *scheme = g_uri_get_scheme(u);
    const char *path = g_uri_get_path(u), *query = g_uri_get_query(u), *fragment = g_uri_get_fragment(u);
    GString *out = g_string_new(scheme && !g_ascii_strcasecmp(scheme, "http") ? "http" : "https");
    g_string_append(out, "://"); g_string_append(out, endpoint);
    g_string_append(out, path && *path ? path : "/");
    if (query) { g_string_append_c(out, '?'); g_string_append(out, query); }
    if (fragment) { g_string_append_c(out, '#'); g_string_append(out, fragment); }
    g_uri_unref(u);
    return g_string_free(out, FALSE);
}
/* the user agent is what makes a site answer with its phone pages; it belongs to the settings
   every tab shares, so it follows the page that is about to load */
static void apply_ua_mode(const char *uri, gboolean mobile) {
    (void)uri;
    if (!default_ua) return;
    const char *want = mobile ? MOBILE_UA : default_ua;
    const char *have = webkit_settings_get_user_agent(wsettings);
    if (!have || strcmp(have, want)) webkit_settings_set_user_agent(wsettings, want);
}
static void apply_ua(const char *uri) { apply_ua_mode(uri, wants_mobile(uri)); }
static tab_t *tab_for_view(WebKitWebView *v) {
    for (int i = 0; i < ntabs; i++) if (tabs[i].view == v) return &tabs[i];
    return NULL;
}
static gboolean set_tab_mobile(WebKitWebView *v, gboolean mobile) {
    tab_t *t = tab_for_view(v);
    if (!t || t->mobile == mobile) return FALSE;
    t->mobile = mobile;
    return TRUE;
}
static void load(WebKitWebView *v, const char *uri) {
    if (!v) return;
    const char *dest = !uri || !*uri || !strcmp(uri, HOME_URI) ? HOME_URI : uri;
    gboolean mobile = wants_mobile(dest);
    char *direct = direct_mobile_navigation(dest);
    if (direct) dest = direct;
    apply_ua_mode(dest, mobile);
    set_tab_mobile(v, mobile);
    if (v == current()) { invalidate(); chrome_sync(); }
    webkit_web_view_load_uri(v, dest);
    g_free(direct);
}
/* A small phone-context shim for Mobile view pages. It only runs when the mobile user agent is
   active: sites often gate menus and players on navigator.maxTouchPoints / ontouchstart, and
   pages without a viewport meta tag would otherwise be laid out as an oversized desktop page. */
static const char mobile_shim_js[] =
"(function(){\n"
"  var ua = navigator.userAgent || '';\n"
"  if (!/Mobile|Android|iPhone|iPad/i.test(ua)) return;\n"
"  try { if (!navigator.maxTouchPoints) Object.defineProperty(Navigator.prototype, 'maxTouchPoints', { configurable: true, get: function () { return 5; } }); } catch (e) {}\n"
"  try { Object.defineProperty(Navigator.prototype, 'msMaxTouchPoints', { configurable: true, get: function () { return 5; } }); } catch (e) {}\n"
"  try { if (!('ontouchstart' in window)) Object.defineProperty(window, 'ontouchstart', { configurable: true, writable: true, value: null }); } catch (e) {}\n"
"  try { if (typeof window.TouchEvent === 'undefined') window.TouchEvent = function TouchEvent() {}; } catch (e) {}\n"
"  try { if (typeof window.Touch === 'undefined') window.Touch = function Touch() {}; } catch (e) {}\n"
"  var ensure = function () {\n"
"    try {\n"
"      var h = document.head; if (!h) return false;\n"
"      if (!document.querySelector('meta[name=\"viewport\" i]')) {\n"
"        var m = document.createElement('meta'); m.name = 'viewport';\n"
"        m.content = 'width=device-width, initial-scale=1, viewport-fit=cover';\n"
"        h.appendChild(m);\n"
"      }\n"
"      return true;\n"
"    } catch (e) { return false; }\n"
"  };\n"
"  if (!ensure()) {\n"
"    try { document.addEventListener('DOMContentLoaded', ensure, { once: true }); } catch (e) {}\n"
"    try {\n"
"      var d = document.documentElement;\n"
"      if (d) {\n"
"        var mo = new MutationObserver(function () { if (ensure()) mo.disconnect(); });\n"
"        mo.observe(d, { childList: true, subtree: true });\n"
"        setTimeout(function () { mo.disconnect(); }, 4000);\n"
"      }\n"
"    } catch (e) {}\n"
"  }\n"
"})();\n";

/* Classic, always-visible scrollbars.  The WPE headless platform's default
 * overlay scrollbars are invisible in this CPU-drawn window and reserve no
 * layout space; a user stylesheet gives every tab and inner scroller (for
 * example YouTube comments) a real, draggable scroll bar. */
static const char scrollbar_css[] =
"::-webkit-scrollbar { width: 15px !important; height: 15px !important; background: #f0f0f0 !important; }\n"
"::-webkit-scrollbar-track { background: #f0f0f0 !important; }\n"
"::-webkit-scrollbar-thumb { background: #c1c1c1 !important; border: 1px solid #a0a0a0 !important; border-radius: 2px !important; min-height: 24px !important; min-width: 24px !important; }\n"
"::-webkit-scrollbar-thumb:hover { background: #a8a8a8 !important; }\n"
"::-webkit-scrollbar-thumb:active { background: #787878 !important; }\n"
"::-webkit-scrollbar-corner { background: #f0f0f0 !important; }\n";

/* ---------------- WPE frame delivery ---------------- */
static void frame_rendered(WPEView *wpe, WPEBuffer *buffer, gpointer data) {
    (void)data;
    tab_t *t = NULL;
    for (int i = 0; i < ntabs; i++) if (tabs[i].wpe == wpe) { t = &tabs[i]; break; }
    if (!t) return;
    const uint8_t *src = NULL;
    gsize size = 0, stride = 0;
    if (WPE_IS_BUFFER_SHM(buffer)) {
        /* 2.54.4's padding-removal helper asserts on some SHM layouts. Read
         * the original bytes and honour their actual stride instead. */
        GBytes *bytes = wpe_buffer_shm_get_data(WPE_BUFFER_SHM(buffer));
        if (bytes) src = g_bytes_get_data(bytes, &size);
        stride = wpe_buffer_shm_get_stride(WPE_BUFFER_SHM(buffer));
        static gboolean told;
        if (!told) { told = TRUE; g_printerr("wrldweb: first SHM frame, stride %u, bytes %u\n", (unsigned)stride, (unsigned)size); }
    } else {
        GError *error = NULL;
        GBytes *bytes = wpe_buffer_import_to_pixels(buffer, &error);
        if (!bytes) {
            g_printerr("wrldweb: cannot import WPE frame: %s\n", error ? error->message : "unsupported buffer");
            g_clear_error(&error);
            return;
        }
        src = g_bytes_get_data(bytes, &size);
        stride = (gsize)wpe_buffer_get_width(buffer) * 4;
    }
    int bw = wpe_buffer_get_width(buffer), bh = wpe_buffer_get_height(buffer);
    if (src && bw > 0 && bh > 0 && stride >= (gsize)bw * 4 && size >= stride * (gsize)bh) {
        /* The active tab at the exact window geometry goes straight into the shared
         * window buffer: one copy per frame instead of buffer->tab->window. Other tabs
         * (and transitional sizes) keep their own snapshot for tab switches/scaling. */
        if (curtab >= 0 && curtab < ntabs && t == &tabs[curtab] && winpx && bw == W && bh == content_h()) {
            int cy = content_y();
            for (int y = 0; y < bh; y++)
                memcpy(winpx + (size_t)(cy + y) * W, src + (size_t)y * stride, (size_t)bw * 4);
            win_live = TRUE;
            win_live_w = W; win_live_h = bh; win_live_cy = cy;
            invalidate();
            return;
        }
        if (t->pw != bw || t->ph != bh) {
            uint32_t *p = realloc(t->pixels, (size_t)bw * bh * 4);
            if (p) { t->pixels = p; t->pw = bw; t->ph = bh; }
        }
        if (t->pixels) {
            for (int y = 0; y < bh; y++) memcpy(t->pixels + (size_t)y * bw, src + (size_t)y * stride, (size_t)bw * 4);
        }
        if (curtab >= 0 && curtab < ntabs && t == &tabs[curtab]) win_live = FALSE;
        invalidate();
    }
}

/* ---------------- tab and page signals ---------------- */
static void on_buffers(WPEView *wpe, WPEBuffer **buffers, guint count, gpointer data) {
    (void)buffers; (void)data;
    g_printerr("wrldweb: %u WPE buffers, view %dx%d, mapped %d\n", count,
        wpe_view_get_width(wpe), wpe_view_get_height(wpe), wpe_view_get_mapped(wpe));
}
static void update_title(tab_t *t) {
    if (!t || t != &tabs[curtab]) return;
    const char *title = webkit_web_view_get_title(t->view);
    char s[180]; snprintf(s, sizeof s, "%s - " APP_NAME, title && *title ? title : "New Tab");
    ioctl(winfd, WRLDWIN_TITLE, s);
}
static void query_scroll(void);
static void on_changed(WebKitWebView *v, GParamSpec *ps, gpointer d) {
    (void)ps; (void)d;
    for (int i = 0; i < ntabs; i++) if (tabs[i].view == v) { update_title(&tabs[i]); break; }
    invalidate(); chrome_sync();
}
static void on_responsive(WebKitWebView *v, GParamSpec *ps, gpointer d) {
    (void)ps; (void)d;
    for (int i = 0; i < ntabs; i++) if (tabs[i].view == v) {
        tabs[i].responsive = webkit_web_view_get_is_web_process_responsive(v);
        if (!tabs[i].responsive) g_printerr("wrldweb: %s stopped responding\n", webkit_web_view_get_uri(v));
        invalidate();
        chrome_sync();
        break;
    }
}
static void on_load(WebKitWebView *v, WebKitLoadEvent e, gpointer d) {
    (void)d;
    const char *uri = webkit_web_view_get_uri(v);
    if (v == current()) {
        set_status(e == WEBKIT_LOAD_FINISHED ? "Done" : "Waiting for the page...");
        if (e == WEBKIT_LOAD_COMMITTED || e == WEBKIT_LOAD_FINISHED) {
            gboolean mob = wants_mobile(uri);
            set_tab_mobile(v, mob);
            apply_ua_mode(uri, mob);
        }
        if (e == WEBKIT_LOAD_COMMITTED) { scroll_y = scroll_h = scroll_vis = 0; page_input = 0; }
        if (e == WEBKIT_LOAD_FINISHED || e == WEBKIT_LOAD_COMMITTED) query_scroll();
    } else if (e == WEBKIT_LOAD_COMMITTED || e == WEBKIT_LOAD_FINISHED) set_tab_mobile(v, wants_mobile(uri));
    invalidate(); chrome_sync();
}
static gboolean on_load_failed(WebKitWebView *v, WebKitLoadEvent e, char *uri, GError *err, gpointer d) {
    (void)e; (void)d;
    const char *current_uri = webkit_web_view_get_uri(v);
    g_printerr("wrldweb: load failed for %s: %s (domain %s, code %d, current %s, loading %d)\n",
        uri ? uri : "(null)", err ? err->message : "error", err ? g_quark_to_string(err->domain) : "none",
        err ? err->code : 0, current_uri ? current_uri : "(null)", webkit_web_view_is_loading(v));
    if (no_supported_nic) {
        set_status("No supported network adapter was found. See Device Manager.");
        webkit_web_view_load_alternate_html(v,
            "<h2>No supported network adapter</h2>"
            "<p>THE WRLD OS could not find a driver for this computer's network hardware.</p>"
            "<p>Open <b>Control Panel &gt; Device Manager</b> and select the network device marked "
            "<b>No driver</b> to see its hardware ID. Local pages and downloaded files still work.</p>",
            uri, NULL);
        return TRUE;
    }
    /* A redirect or a newer navigation cancels the old request. Its late failure must not replace
       the page that superseded it with WebKit's "Operation was cancelled" error document. */
    if (err && g_error_matches(err, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED)
        && (webkit_web_view_is_loading(v) || (current_uri && uri && strcmp(current_uri, uri)))) {
        set_status("Waiting for the page...");
        return TRUE;
    }
    char *s = g_strdup_printf("Could not open %s: %s", uri, err ? err->message : "error");
    set_status(s); g_free(s);
    return FALSE;
}
static void on_target(WebKitWebView *v, WebKitHitTestResult *h, guint mods, gpointer d) {
    (void)mods; (void)d;
    if (v != current()) return;
    if (webkit_hit_test_result_context_is_image(h)) {
        const char *iu = webkit_hit_test_result_get_image_uri(h);
        snprintf(image_url, sizeof image_url, "%s", iu ? iu : "");
    } else {
        image_url[0] = 0;
    }
    if (webkit_hit_test_result_context_is_link(h)) {
        const char *u = webkit_hit_test_result_get_link_uri(h);
        snprintf(hover_url, sizeof hover_url, "%s", u ? u : "");
        set_status(u);
    } else {
        hover_url[0] = 0;
        set_status(NULL);
    }
    chrome_sync();
}
static void on_find_found(WebKitFindController *fc, guint count, gpointer d) {
    (void)d;
    if (webkit_find_controller_get_web_view(fc) != current()) return;
    if (count == 1) snprintf(find_status, sizeof find_status, "1 match");
    else if (count > 1) snprintf(find_status, sizeof find_status, "%u matches", count);
    else snprintf(find_status, sizeof find_status, "Not found");
    chrome_sync();
}
static void on_find_failed(WebKitFindController *fc, gpointer d) {
    (void)d;
    if (webkit_find_controller_get_web_view(fc) != current()) return;
    snprintf(find_status, sizeof find_status, "Not found");
    chrome_sync();
}
/* WebKit writes its own complaints (an assertion, an allocator refusal, a codec's error) to
   standard error, which is the log file. When a page dies, put the end of that file on the
   boot console: it is the only place a crash can be read from, and the reason is never shown
   to the user. */
static void log_tail(const char *why) {
    struct stat st;
    if (stat(LOG_PATH, &st) || st.st_size <= 0) { g_print("wrldweb: %s, no log file\n", why); return; }
    int fd = open(LOG_PATH, O_RDONLY);
    if (fd < 0) return;
    off_t len = st.st_size, want = len > 2600 ? len - 2600 : 0;
    char buf[2816];
    ssize_t got = 0;
    if (lseek(fd, want, SEEK_SET) >= 0) {
        got = read(fd, buf, sizeof buf - 1);
        if (got > 0) { buf[got] = 0; }
    }
    close(fd);
    if (got <= 0) return;
    char *nl = strchr(buf, '\n');                 /* start at a whole line */
    if (nl && nl[1]) g_print("wrldweb: %s, log before it:\n%s\n", why, nl + 1);
    else g_print("wrldweb: %s, log before it:\n%s\n", why, buf);
}
static void on_crashed(WebKitWebView *v, WebKitWebProcessTerminationReason r, gpointer d) {
    (void)d;
    if (shutting_down) return;
    log_tail(r == WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT ? "the page used too much memory"
             : r == WEBKIT_WEB_PROCESS_CRASHED ? "the web process crashed" : "the web process was terminated");
    webkit_web_view_load_alternate_html(v, r == WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT
        ? "<h2>This page used too much memory</h2><p>Reload it, or close other tabs first.</p>"
        : "<h2>This page stopped working</h2><p>Press F5 to load it again.</p>", webkit_web_view_get_uri(v), NULL);
}
static WebKitWebView *on_create(WebKitWebView *v, WebKitNavigationAction *a, gpointer d) {
    (void)a; (void)d;
    return new_tab(NULL, v, TRUE);
}
static gboolean response_is_attachment(WebKitURIResponse *r) {
    if (!r) return FALSE;
    SoupMessageHeaders *h = webkit_uri_response_get_http_headers(r);
    const char *disp = h ? soup_message_headers_get_one(h, "Content-Disposition") : NULL;
    if (disp) {
        char *low = g_ascii_strdown(disp, -1);
        gboolean att = strstr(low, "attachment") != NULL;
        g_free(low);
        if (att) return TRUE;
    }
    return FALSE;
}
static gboolean mime_is_html(const char *mime) {
    if (!mime) return FALSE;
    while (g_ascii_isspace(*mime)) mime++;
    char *type = g_strdup(mime);
    char *semi = strchr(type, ';');
    if (semi) *semi = 0;
    g_strstrip(type);
    gboolean html = !g_ascii_strcasecmp(type, "text/html") || !g_ascii_strcasecmp(type, "application/xhtml+xml");
    g_free(type);
    return html;
}
static gboolean filename_is_file(const char *name) {
    const char *base = name ? strrchr(name, '/') : NULL;
    base = base ? base + 1 : name;
    const char *dot = base ? strrchr(base, '.') : NULL;
    if (!dot || !dot[1]) return FALSE;
    static const char *const page_exts[] = {
        "html", "htm", "xhtml", "xht", "shtml", "shtm", "mhtml", "mht",
        "php", "php3", "php4", "php5", "phtml", "asp", "aspx", "ashx", "asmx",
        "jsp", "jspx", "cfm", "cgi", "pl", "do", "action", NULL
    };
    for (unsigned i = 0; page_exts[i]; i++)
        if (!g_ascii_strcasecmp(dot + 1, page_exts[i])) return FALSE;
    return TRUE;
}
static gboolean response_is_download(WebKitURIResponse *r) {
    if (!r) return FALSE;
    if (response_is_attachment(r)) return TRUE;
    const char *mime = webkit_uri_response_get_mime_type(r);
    if (mime && *mime && !mime_is_html(mime)) return TRUE;
    const char *suggested = webkit_uri_response_get_suggested_filename(r);
    if (filename_is_file(suggested)) return TRUE;
    GUri *u = g_uri_parse(webkit_uri_response_get_uri(r), G_URI_FLAGS_NONE, NULL);
    const char *path = u ? g_uri_get_path(u) : NULL;
    gboolean yes = filename_is_file(path);
    if (u) g_uri_unref(u);
    return yes;
}
/* Local file pages (C:\...\page.html) have no HTTP MIME header; WebKit may report their
 * MIME type as unsupported (or text/plain) and offer a download or show source, so accept
 * page-like local files and, when needed, load HTML bytes explicitly as text/html. */
static gboolean uri_has_ext(const char *uri, gboolean html_only) {
    if (!uri || g_ascii_strncasecmp(uri, "file:", 5)) return FALSE;
    GUri *u = g_uri_parse(uri, G_URI_FLAGS_NONE, NULL);
    const char *path = u ? g_uri_get_path(u) : NULL;
    const char *dot = path ? strrchr(path, '.') : NULL;
    gboolean yes = FALSE;
    if (dot) {
        static const char *const html_exts[] = {
            "html", "htm", "xhtml", "xht", "shtml", "shtm", "mhtml", "mht", NULL
        };
        static const char *const page_exts[] = {
            "html", "htm", "xhtml", "xht", "shtml", "shtm", "mhtml", "mht",
            "txt", "xml", "svg", "css", "js", NULL
        };
        const char *const *list = html_only ? html_exts : page_exts;
        for (unsigned i = 0; list[i]; i++)
            if (!g_ascii_strcasecmp(dot + 1, list[i])) { yes = TRUE; break; }
    }
    if (u) g_uri_unref(u);
    return yes;
}
static gboolean local_page_uri(const char *uri) { return uri_has_ext(uri, FALSE); }
typedef struct { WebKitWebView *v; char *uri; } local_html_load_t;
static gboolean local_html_idle(gpointer p) {
    local_html_load_t *t = p;
    char *path = g_filename_from_uri(t->uri, NULL, NULL);
    char *data = NULL; gsize len = 0;
    if (path && g_file_get_contents(path, &data, &len, NULL)) {
        GBytes *b = g_bytes_new_take(data, len);
        webkit_web_view_load_bytes(t->v, b, "text/html", NULL, t->uri);
        g_bytes_unref(b);
        set_status("Loading local page...");
    }
    g_free(path); g_free(t->uri);
    g_object_unref(t->v);
    g_free(t);
    return G_SOURCE_REMOVE;
}
static gboolean on_policy(WebKitWebView *v, WebKitPolicyDecision *dec, WebKitPolicyDecisionType type, gpointer d) {
    (void)d;
    if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) {
        WebKitNavigationAction *a = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(dec));
        const char *dest = webkit_uri_request_get_uri(webkit_navigation_action_get_request(a));
        if (v == current()) {
            gboolean mob = wants_mobile(dest);
            set_tab_mobile(v, mob);
            apply_ua_mode(dest, mob);         /* a link to a social site asks for its phone pages */
        }
        if (webkit_navigation_action_get_mouse_button(a) == 2) {
            new_tab(dest, v, FALSE);
            webkit_policy_decision_ignore(dec);
            return TRUE;
        }
    }
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
        WebKitResponsePolicyDecision *rd = WEBKIT_RESPONSE_POLICY_DECISION(dec);
        WebKitURIResponse *resp = webkit_response_policy_decision_get_response(rd);
        const char *uri = resp ? webkit_uri_response_get_uri(resp) : NULL;
        gboolean unsupported = !webkit_response_policy_decision_is_mime_type_supported(rd) || response_is_download(resp);
        if (webkit_response_policy_decision_is_main_frame_main_resource(rd) && unsupported) {
            if (uri_has_ext(uri, TRUE)) {
                local_html_load_t *t = g_new0(local_html_load_t, 1);
                t->v = g_object_ref(v); t->uri = g_strdup(uri);
                webkit_policy_decision_ignore(dec);
                g_idle_add(local_html_idle, t);
                return TRUE;
            }
            if (!local_page_uri(uri)) {
                webkit_policy_decision_download(dec);
                return TRUE;
            }
        }
    }
    return FALSE;
}
static void on_close_req(WebKitWebView *v, gpointer d) { (void)d; close_tab(v); }

#define WRLDWEB_WPE 1
#include "../linux-webkitgtk/wrldweb-adblock.h"
static void chrome_sync(void);
#include "wrldweb-download.h"

/* The width of the native scroll bar belongs to whichever box actually scrolls the page:
 * the viewport on ordinary pages, or the largest visible overflow:auto/scroll box when a
 * site keeps the document still and scrolls a panel (for example #main on Vimm's Lair). */
static const char scroll_js[] =
    "(function(){"
    "var d=document,de=d.documentElement,b=d.body,se=d.scrollingElement||de;"
    "function ok(e){if(!e||e.scrollHeight<=e.clientHeight+1)return false;var o=getComputedStyle(e).overflowY;return o==='auto'||o==='scroll'||o==='overlay';}"
    "var el=null;"
    "if(se&&se.scrollHeight>se.clientHeight+1)el=se;"
    "else{var c=window.__wrldScrollEl;"
    "if(c&&c.isConnected&&ok(c))el=c;"
    "else{var now=Date.now();"
    "if(now-(window.__wrldScanTime||0)>700){window.__wrldScanTime=now;"
    "var all=d.querySelectorAll('*'),best=null,bestA=0;"
    "for(var i=0;i<all.length;i++){var e=all[i];if(!ok(e))continue;var r=e.getBoundingClientRect();"
    "if(r.width<40||r.height<40||r.bottom<=0||r.top>=window.innerHeight||r.right<=0||r.left>=window.innerWidth)continue;"
    "var vw=Math.min(r.right,window.innerWidth)-Math.max(r.left,0),vh=Math.min(r.bottom,window.innerHeight)-Math.max(r.top,0);"
    "var a=vw*vh;if(a>bestA){bestA=a;best=e;}}el=best;}}}"
    "window.__wrldScrollEl=el;"
    "var y=0,h=0,v=window.innerHeight||de.clientHeight||0;"
    "if(el){y=Math.round(el.scrollTop||0);var root=(el===se||el===de||el===b);"
    "h=el.scrollHeight||0;if(root){h=Math.max(h,(de&&de.scrollHeight)||0,(b&&b.scrollHeight)||0);v=window.innerHeight||de.clientHeight||0;}else v=el.clientHeight;}"
    "else h=v;"
    "var a=d.activeElement,edit=0;"
    "if(a&&a!==d.body&&a!==de){var t=(a.tagName||'').toUpperCase();edit=(a.isContentEditable||t==='INPUT'||t==='TEXTAREA'||t==='SELECT'||t==='BUTTON')?1:0;}"
    "return JSON.stringify([y,h,v,edit]);})()";
static void scroll_metrics_cb(GObject *obj, GAsyncResult *res, gpointer data) {
    (void)data;
    WebKitWebView *v = WEBKIT_WEB_VIEW(obj);
    GError *err = NULL;
    JSCValue *val = webkit_web_view_evaluate_javascript_finish(v, res, &err);
    if (val) {
        if (jsc_value_is_string(val) && v == current()) {
            char *js = jsc_value_to_string(val);
            int y = 0, h = 0, vis = 0, edit = 0;
            if (js && sscanf(js, "[%d,%d,%d,%d]", &y, &h, &vis, &edit) == 4) {
                if (y != scroll_y || h != scroll_h || vis != scroll_vis || edit != page_input) {
                    scroll_y = y; scroll_h = h; scroll_vis = vis; page_input = edit;
                    invalidate(); chrome_sync();
                }
            }
            g_free(js);
        }
        g_object_unref(val);
    }
    g_clear_error(&err);
}
static void query_scroll(void) {
    WebKitWebView *v = current();
    if (!v || shutting_down) return;
    webkit_web_view_evaluate_javascript(v, scroll_js, -1, NULL, NULL, NULL, scroll_metrics_cb, NULL);
}
static gboolean query_scroll_timeout(gpointer data) { (void)data; query_scroll(); return G_SOURCE_REMOVE; }
static void scroll_to(int y) {
    WebKitWebView *v = current(); if (!v) return;
    int ty = y < 0 ? 0 : y;
    char js[360];
    snprintf(js, sizeof js,
        "(function(){var e=window.__wrldScrollEl,y=%d;if(!e){window.scrollTo(0,y);return;}"
        "var se=document.scrollingElement||document.documentElement,de=document.documentElement,b=document.body;"
        "e.scrollTop=y;if(e===se||e===de||e===b)window.scrollTo(0,y);})()", ty);
    webkit_web_view_evaluate_javascript(v, js, -1, NULL, NULL, NULL, NULL, NULL);
    g_timeout_add(120, query_scroll_timeout, NULL);
}
static void chrome_sync(void) {
    if (winfd < 0) return;
    struct wrldwin_chrome st;
    memset(&st, 0, sizeof st);
    st.magic = WRLDWIN_CHROME_MAGIC; st.version = WRLDWIN_CHROME_VERSION; st.size = sizeof st;
    WebKitWebView *v = current();
    const char *u = v ? webkit_web_view_get_uri(v) : NULL;
    gboolean loading = v && webkit_web_view_is_loading(v);
    gboolean secure = u && g_str_has_prefix(u, "https://");
    gboolean local = !u || g_str_has_prefix(u, "file:") || g_str_has_prefix(u, "wrld:") || g_str_has_prefix(u, "about:") || strstr(u, "://localhost") || strstr(u, "://127.");
    if (v) {
        if (webkit_web_view_can_go_back(v)) st.flags |= WRLDWIN_CF_CAN_BACK;
        if (webkit_web_view_can_go_forward(v)) st.flags |= WRLDWIN_CF_CAN_FWD;
        if (loading) st.flags |= WRLDWIN_CF_LOADING;
        if (secure) st.flags |= WRLDWIN_CF_SECURE;
        if (local) st.flags |= WRLDWIN_CF_LOCAL;
        st.zoom = (int32_t)(webkit_web_view_get_zoom_level(v) * 100.0 + 0.5);
    }
    if (curtab >= 0 && curtab < ntabs && tabs[curtab].mobile) st.flags |= WRLDWIN_CF_MOBILE;
    if (curtab >= 0 && curtab < ntabs && !tabs[curtab].responsive) st.flags |= WRLDWIN_CF_UNRESPONSIVE;
    if (no_supported_nic) st.flags |= WRLDWIN_CF_OFFLINE;
    if (page_input) st.flags |= WRLDWIN_CF_PAGE_INPUT;
    st.curtab = curtab; st.ntabs = ntabs;
    for (int i = 0; i < ntabs && i < WRLDWIN_CHROME_TABS; i++) {
        const char *ti = webkit_web_view_get_title(tabs[i].view);
        if (ti) snprintf(st.tabs[i].title, sizeof st.tabs[i].title, "%s", ti);
        if (webkit_web_view_is_loading(tabs[i].view)) st.tabs[i].flags |= WRLDWIN_CF_LOADING;
        if (i == curtab) st.tabs[i].flags |= WRLDWIN_CF_TAB_ACTIVE;
    }
    if (u) snprintf(st.url, sizeof st.url, "%s", u);
    snprintf(st.status, sizeof st.status, "%s", status_text);
    snprintf(st.hover_url, sizeof st.hover_url, "%s", hover_url);
    snprintf(st.image_url, sizeof st.image_url, "%s", image_url);
    snprintf(st.find_status, sizeof st.find_status, "%s", find_status);
    st.scroll_y = scroll_y; st.scroll_h = scroll_h; st.scroll_vis = scroll_vis;
    dl_fill_state(&st);
    ioctl(winfd, WRLDWIN_CHROME, &st);
}

/* Every tab renders at the real window size (1 CSS pixel = 1 pixel), including Mobile view.
 * Mobile pages stay at their normal desktop scale; they only receive the phone user agent,
 * touch hints and viewport meta so they use their lighter responsive stylesheet. */
static void resize_views(void) {
    int vw = MAX(1, W), vh = MAX(1, content_h());
    /* Keep the current tab's direct-to-window frame as its snapshot before the layout
     * changes (the window buffer still holds it at its old geometry). */
    if (curtab >= 0 && curtab < ntabs) snapshot_win_to_tab(&tabs[curtab]);
    win_live = FALSE;
    for (int i = 0; i < ntabs; i++) {
        tabs[i].vw = vw; tabs[i].vh = vh;
        wpe_view_resized(tabs[i].wpe, vw, vh);
        if (i == curtab) wpe_view_focus_in(tabs[i].wpe);
        else wpe_view_focus_out(tabs[i].wpe);
        if (i == curtab) wpe_view_map(tabs[i].wpe); else wpe_view_unmap(tabs[i].wpe);
    }
    invalidate();
}
/* Capture the current tab's direct-to-window frame before switching away from it. */
static void snapshot_win_to_tab(tab_t *t) {
    if (!win_live || !t || !winpx) return;
    int lw = win_live_w, lh = win_live_h, cy = win_live_cy;
    if (lw <= 0 || lh <= 0) { win_live = FALSE; return; }
    if (t->pw != lw || t->ph != lh) {
        uint32_t *p = realloc(t->pixels, (size_t)lw * lh * 4);
        if (!p) { win_live = FALSE; return; }
        t->pixels = p; t->pw = lw; t->ph = lh;
    }
    for (int y = 0; y < lh; y++)
        memcpy(t->pixels + (size_t)y * lw, winpx + (size_t)(cy + y) * lw, (size_t)lw * 4);
    win_live = FALSE;
}
static void select_tab(int i) {
    if (i < 0 || i >= ntabs) return;
    if (curtab >= 0 && curtab < ntabs) snapshot_win_to_tab(&tabs[curtab]);
    curtab = i;
    hover_url[0] = 0; image_url[0] = 0; find_status[0] = 0; status_text[0] = 0;     /* do not carry the old tab's link into the new one */
    const char *u = webkit_web_view_get_uri(current());
    set_tab_mobile(current(), wants_mobile(u));
    apply_ua(u);
    update_title(&tabs[curtab]);
    scroll_y = scroll_h = scroll_vis = 0; page_input = 0;
    resize_views();
    query_scroll();
    chrome_sync();
}
static void close_tab(WebKitWebView *v) {
    int at = -1;
    for (int i = 0; i < ntabs; i++) if (tabs[i].view == v) { at = i; break; }
    if (at < 0) return;
    if (ntabs == 1) { running = 0; return; }
    if (at == curtab) win_live = FALSE;
    wpe_view_unmap(tabs[at].wpe);
    g_object_unref(tabs[at].view);
    free(tabs[at].pixels);
    memmove(&tabs[at], &tabs[at + 1], (ntabs - at - 1) * sizeof *tabs);
    ntabs--;
    if (curtab >= at) curtab--;
    if (curtab < 0) curtab = 0;
    select_tab(curtab);
}
static WebKitWebView *new_tab(const char *uri, WebKitWebView *related, gboolean show) {
    if (ntabs >= MAX_TABS) { set_status("Close a tab before opening another one."); return current(); }
    WebKitWebsitePolicies *pol = webkit_website_policies_new_with_policies("autoplay", WEBKIT_AUTOPLAY_ALLOW, NULL);
    WebKitWebView *v = related
        ? WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "display", display, "related-view", related,
            "settings", wsettings, "website-policies", pol, "user-content-manager", ucm, NULL))
        : WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "display", display, "web-context", wctx,
            "network-session", session, "settings", wsettings, "website-policies", pol, "user-content-manager", ucm, NULL));
    g_object_unref(pol);
    tab_t *t = &tabs[ntabs++];
    memset(t, 0, sizeof *t);
    t->view = v; t->wpe = webkit_web_view_get_wpe_view(v); t->responsive = TRUE;
    t->mobile = wants_mobile(uri); t->vw = W; t->vh = content_h();
    g_signal_connect(t->wpe, "buffer-rendered", G_CALLBACK(frame_rendered), NULL);
    g_signal_connect(t->wpe, "buffers-changed", G_CALLBACK(on_buffers), NULL);
    g_signal_connect(v, "notify::title", G_CALLBACK(on_changed), NULL);
    g_signal_connect(v, "notify::uri", G_CALLBACK(on_changed), NULL);
    g_signal_connect(v, "notify::estimated-load-progress", G_CALLBACK(on_changed), NULL);
    g_signal_connect(v, "notify::is-loading", G_CALLBACK(on_changed), NULL);
    g_signal_connect(v, "notify::zoom-level", G_CALLBACK(on_changed), NULL);
    g_signal_connect(v, "notify::is-web-process-responsive", G_CALLBACK(on_responsive), NULL);
    g_signal_connect(v, "load-changed", G_CALLBACK(on_load), NULL);
    g_signal_connect(v, "load-failed", G_CALLBACK(on_load_failed), NULL);
    g_signal_connect(v, "mouse-target-changed", G_CALLBACK(on_target), NULL);
    WebKitFindController *fc = webkit_web_view_get_find_controller(v);
    if (fc) {
        g_signal_connect(fc, "found-text", G_CALLBACK(on_find_found), NULL);
        g_signal_connect(fc, "failed-to-find-text", G_CALLBACK(on_find_failed), NULL);
    }
    g_signal_connect(v, "create", G_CALLBACK(on_create), NULL);
    g_signal_connect(v, "decide-policy", G_CALLBACK(on_policy), NULL);
    g_signal_connect(v, "close", G_CALLBACK(on_close_req), NULL);
    g_signal_connect(v, "web-process-terminated", G_CALLBACK(on_crashed), NULL);
    if (show || curtab < 0) select_tab(ntabs - 1); else resize_views();
    if (uri || !related) load(v, uri);
    chrome_sync();
    return v;
}

/* ---------------- navigation and commands ---------------- */
/* C:\Samples\Welcome.html and file:///C:/Samples/Welcome.html both name the WRLD VFS drive,
 * mounted in the Linux layer at /mnt/c. */
static char *file_uri_to_linux(const char *t) {
    const char *p = t;
    if (!g_ascii_strncasecmp(p, "file:", 5)) { p += 5; while (*p == '/') p++; }
    if (!g_ascii_isalpha(p[0]) || p[1] != ':' || (p[2] != '/' && p[2] != '\\')) return NULL;
    GString *s = g_string_new("/mnt/");
    g_string_append_c(s, g_ascii_tolower(p[0]));
    for (const char *q = p + 2; *q; q++) g_string_append_c(s, (*q == '\\') ? '/' : *q);
    char *unixp = g_string_free(s, FALSE);
    char *uri = g_filename_to_uri(unixp, NULL, NULL);
    g_free(unixp);
    return uri;
}
static char *guess_uri(const char *t) {
    while (*t == ' ') t++;
    if (!*t) return g_strdup(HOME_URI);
    char *local = file_uri_to_linux(t);
    if (local) return local;
    if (strstr(t, "://") || g_str_has_prefix(t, "about:") || g_str_has_prefix(t, "data:") || g_str_has_prefix(t, "wrld:")) return g_strdup(t);
    if (strchr(t, ' ') || (!strchr(t, '.') && !g_str_has_prefix(t, "localhost"))) {
        char *q = g_uri_escape_string(t, NULL, TRUE), *u = g_strconcat(SEARCH_URI, q, NULL);
        g_free(q); return u;
    }
    gboolean plain = g_ascii_isdigit(t[0]) || g_str_has_prefix(t, "localhost") || strchr(t, ':');
    return g_strconcat(plain ? "http://" : "https://", t, NULL);
}
static void go_search_text(const char *text) {
    if (!text || !*text) return;
    char *q = g_uri_escape_string(text, NULL, TRUE), *u = g_strconcat(SEARCH_URI, q, NULL);
    load(current(), u); g_free(q); g_free(u); resize_views();
}
static void zoom(double f) {
    WebKitWebView *v = current(); if (!v) return;
    double z = f == 0 ? 1.0 : webkit_web_view_get_zoom_level(v) * f;
    webkit_web_view_set_zoom_level(v, CLAMP(z, 0.3, 3.0)); invalidate();
}
static void find_now(gboolean back) {
    WebKitFindController *fc = webkit_web_view_get_find_controller(current());
    if (!fc) return;
    if (!*find_text) { webkit_find_controller_search_finish(fc); find_status[0] = 0; chrome_sync(); return; }
    snprintf(find_status, sizeof find_status, "Searching...");
    if (g_strcmp0(webkit_find_controller_get_search_text(fc), find_text))
        webkit_find_controller_search(fc, find_text, WEBKIT_FIND_OPTIONS_CASE_INSENSITIVE | WEBKIT_FIND_OPTIONS_WRAP_AROUND, 1000);
    else if (back) webkit_find_controller_search_previous(fc); else webkit_find_controller_search_next(fc);
    chrome_sync();
}
static void show_find(gboolean on) {
    find_open = on;
    if (!on) {
        find_status[0] = 0;
        WebKitFindController *fc = webkit_web_view_get_find_controller(current());
        if (fc) webkit_find_controller_search_finish(fc);
    }
    resize_views();
}
static void history_cleared(GObject *o, GAsyncResult *r, gpointer d) {
    (void)d;
    gboolean ok = webkit_website_data_manager_clear_finish(WEBKIT_WEBSITE_DATA_MANAGER(o), r, NULL);
    set_status(ok ? "Browsing history deleted: cookies, cached files and site data." : "The browsing history could not be deleted.");
}

enum { A_NEW, A_CLOSE, A_EXIT, A_FIND, A_BACK, A_FORWARD, A_HOME, A_STOP, A_RELOAD,
       A_ZOOM_IN, A_ZOOM_OUT, A_ZOOM_RESET, A_CLEAR, A_ABOUT, A_ADDRESS, A_ADD_FAV, A_FAVORITE, A_MOBILE,
       A_DOWNLOAD_PAGE };
static void do_action(int action, const char *arg) {
    WebKitWebView *v = current();
    switch (action) {
    case A_NEW: new_tab(HOME(), NULL, TRUE); break;
    case A_CLOSE: close_tab(v); break;
    case A_EXIT: running = 0; break;
    case A_FIND: show_find(TRUE); break;
    case A_BACK: webkit_web_view_go_back(v); break;
    case A_FORWARD: webkit_web_view_go_forward(v); break;
    case A_HOME: load(v, HOME()); break;
    case A_STOP: webkit_web_view_stop_loading(v); break;
    case A_RELOAD: apply_ua(webkit_web_view_get_uri(v)); webkit_web_view_reload(v); break;
    case A_ZOOM_IN: zoom(1.1); break;
    case A_ZOOM_OUT: zoom(1 / 1.1); break;
    case A_ZOOM_RESET: zoom(0); break;
    case A_MOBILE: {
        /* Tools > Mobile view: switch this site on or off by hand and reload it in the new mode */
        const char *u = webkit_web_view_get_uri(v);
        char *h = g_strdup(uri_host(u));
        if (!*h) { g_free(h); set_status("This page has no site name to switch."); break; }
        gboolean on = wants_mobile_host(h);
        if (on) {
            if (!add_rule(blocked, &nblocked, (int)(sizeof blocked / sizeof *blocked), h)) {
                set_status("Mobile view is already off for too many sites."); g_free(h); break;
            }
            remove_rule(forced, &nforced, h);
        } else {
            if (!add_rule(forced, &nforced, (int)(sizeof forced / sizeof *forced), h)) {
                set_status("Mobile view is already on for too many sites."); g_free(h); break;
            }
            remove_rule(blocked, &nblocked, h);
        }
        gboolean now = wants_mobile_host(h);
        g_free(h);
        set_tab_mobile(v, now);
        apply_ua_mode(u, now);
        set_status(now ? "Mobile view is on for this site." : "Mobile view is off for this site.");
        webkit_web_view_reload_bypass_cache(v);
        break;
    }
    case A_CLEAR: webkit_website_data_manager_clear(webkit_network_session_get_website_data_manager(session), WEBKIT_WEBSITE_DATA_ALL, 0, NULL, history_cleared, NULL); break;
    case A_ABOUT: {
        char *html = g_strdup_printf("<!doctype html><title>About The WRLD Browser</title><body style=\"font-family:'Liberation Sans',sans-serif;margin:40px\">"
            "<h1 style='font-weight:normal'>The WRLD Browser</h1><p>WPE WebKit %u.%u.%u in THE WRLD OS's Linux layer.</p>"
            "<p>The page is rendered by WPE WebKit; the buttons, address bar, scroll bar and icons are native WRLD OS controls.</p>"
            "<p>Pages are drawn on the CPU. Downloads go to Downloads in your user folder; cookies are kept in your profile.</p>"
            "<p>The built-in browser is still there: run <code>start classicbrowser</code> in the Command Prompt.</p>",
            webkit_get_major_version(), webkit_get_minor_version(), webkit_get_micro_version());
        webkit_web_view_load_html(new_tab(NULL, NULL, TRUE), html, "about:wrld"); g_free(html); break;
    }
    case A_ADDRESS: break;
    case A_ADD_FAV: set_status("Favorites are fixed in this version: the page's address is in the address bar to copy."); break;
    case A_FAVORITE: load(v, arg); break;
    case A_DOWNLOAD_PAGE: {
        const char *u = v ? webkit_web_view_get_uri(v) : NULL;
        if (u && *u && !g_str_has_prefix(u, "about:") && !g_str_has_prefix(u, "data:")) {
            webkit_web_view_download_uri(v, u);
            set_status("Downloading...");
        } else set_status("There is no page to download.");
        break;
    }
    }
    invalidate(); chrome_sync();
}

/* ---------------- page image only (native WRLD OS chrome is drawn over it) ---------------- */
static void draw_frame(void) {
    if (!winpx) return;
    int cy = content_y(), ch = content_h();
    if (win_live && curtab >= 0 && curtab < ntabs) {
        /* frame_rendered already wrote the page pixels into the shared window buffer */
    } else if (curtab >= 0 && tabs[curtab].pixels) {
        tab_t *t = &tabs[curtab];
        if (t->pw == W && t->ph == ch) {
            for (int y = 0; y < ch; y++)
                memcpy(winpx + (size_t)(cy + y) * W, t->pixels + (size_t)y * t->pw, (size_t)W * 4);
        } else {
            for (int y = 0; y < ch; y++) {
                int sy = (int)((long long)y * t->ph / MAX(1, ch));
                const uint32_t *sr = t->pixels + (size_t)sy * t->pw;
                uint32_t *dr = winpx + (size_t)(cy + y) * W;
                for (int x = 0; x < W; x++) {
                    int sx = (int)((long long)x * t->pw / MAX(1, W));
                    dr[x] = sr[sx] | 0xFF000000u;
                }
            }
        }
    } else if (ch > 0) {
        /* No page frame yet: clear just the page area; native chrome covers the rest. */
        const uint32_t bg = 0xFFF4F7FB;
        for (int y = 0; y < ch; y++) {
            uint32_t *dr = winpx + (size_t)(cy + y) * W;
            for (int x = 0; x < W; x++) dr[x] = bg;
        }
    }
    ioctl(winfd, WRLDWIN_PRESENT, 0);
    dirty = 0;
}

/* ---------------- input ---------------- */
static WPEModifiers wpe_mods(uint32_t m) {
    return (m & 2 ? WPE_MODIFIER_KEYBOARD_CONTROL : 0) | (m & 1 ? WPE_MODIFIER_KEYBOARD_SHIFT : 0) | (m & 4 ? WPE_MODIFIER_KEYBOARD_ALT : 0);
}
static const char sc_lower[] = { 0, 27, '1','2','3','4','5','6','7','8','9','0','-','=', 8, 9,
    'q','w','e','r','t','y','u','i','o','p','[',']', 10, 0, 'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
    'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' ' };
static const char sc_upper[] = { 0, 27, '!','@','#','$','%','^','&','*','(',')','_','+', 8, 9,
    'Q','W','E','R','T','Y','U','I','O','P','{','}', 10, 0, 'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|',
    'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' ' };
static int evdev_code(uint32_t key) {
    if (key >= 0x100) {
        static const int special[] = { 1, 14, 15, 28, 29, 42, 54, 56, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
                                       103, 108, 105, 106, 102, 107, 104, 109, 110, 111, 125, 127 };
        unsigned i = key - 0x100; return i < G_N_ELEMENTS(special) ? special[i] : 0;
    }
    for (int i = 1; i < (int)sizeof sc_lower; i++) if (sc_lower[i] == (char)key || sc_upper[i] == (char)key) return i;
    return 0;
}
static guint keyval(uint32_t code, uint32_t ch) {
    if (code < 0x100) return ch >= 32 ? ch : code;
    static const guint special[] = {
        WPE_KEY_Escape, WPE_KEY_BackSpace, WPE_KEY_Tab, WPE_KEY_Return, WPE_KEY_Control_L, WPE_KEY_Shift_L, WPE_KEY_Shift_R, WPE_KEY_Alt_L, WPE_KEY_Caps_Lock,
        WPE_KEY_F1, WPE_KEY_F2, WPE_KEY_F3, WPE_KEY_F4, WPE_KEY_F5, WPE_KEY_F6, WPE_KEY_F7, WPE_KEY_F8, WPE_KEY_F9, WPE_KEY_F10, WPE_KEY_F11, WPE_KEY_F12,
        WPE_KEY_Up, WPE_KEY_Down, WPE_KEY_Left, WPE_KEY_Right, WPE_KEY_Home, WPE_KEY_End,
        WPE_KEY_Prior, WPE_KEY_Next, WPE_KEY_Insert, WPE_KEY_Delete,
        WPE_KEY_Super_L, WPE_KEY_Menu, WPE_KEY_Num_Lock
    };
    unsigned i = code - 0x100; return i < G_N_ELEMENTS(special) ? special[i] : 0;
}
static void page_pointer(WPEEventType type, int x, int y, int button, uint32_t mods) {
    WPEView *v = current_wpe(); if (!v) return;
    tab_t *t = &tabs[curtab];
    double sx = t->vw > 0 ? (double)t->vw / MAX(1, W) : 1.0;
    double sy = t->vh > 0 ? (double)t->vh / MAX(1, content_h()) : 1.0;
    double px = x * sx, py = (y - content_y()) * sy;
    /* WPEEvent carries pressed buttons in its modifiers; WebKit ignores the click when a
     * mousedown/mouseup arrives with no pointer button in that mask. */
    static guint pointer_buttons;
    guint bit = button >= 1 && button <= 3 ? (guint)(WPE_MODIFIER_POINTER_BUTTON1 << (button - 1)) : 0;
    if (type == WPE_EVENT_POINTER_DOWN) pointer_buttons |= bit;
    else if (type == WPE_EVENT_POINTER_UP) pointer_buttons &= ~bit;
    WPEModifiers wmods = wpe_mods(mods) | (WPEModifiers)pointer_buttons;
    WPEEvent *e = NULL;
    if (type == WPE_EVENT_POINTER_DOWN || type == WPE_EVENT_POINTER_UP) {
        uint32_t now = monotonic_ms();
        if (type == WPE_EVENT_POINTER_DOWN) {
            press_count = button == last_button && now - last_button_time < 500 ? press_count + 1 : 1;
            last_button = button; last_button_time = now;
        }
        /* WPE only accepts a non-zero press count on POINTER_DOWN; passing the
         * previous count for POINTER_UP makes wpe_event_pointer_button_new()
         * reject the event, so releases (and clicks) would never reach the page. */
        e = wpe_event_pointer_button_new(type, v, WPE_INPUT_SOURCE_MOUSE, now, wmods, button, px, py,
                                         type == WPE_EVENT_POINTER_DOWN ? press_count : 0);
    } else {
        static double oldx, oldy;
        e = wpe_event_pointer_move_new(type, v, WPE_INPUT_SOURCE_MOUSE, monotonic_ms(), wmods, px, py, px - oldx, py - oldy);
        oldx = px; oldy = py;
    }
    if (e) { wpe_view_event(v, e); wpe_event_unref(e); }
}
static void page_key(struct wrldwin_event *ev) {
    WPEView *v = current_wpe(); if (!v) return;
    WPEEvent *e = wpe_event_keyboard_new(ev->type == WRLDWIN_EV_KEY_DOWN ? WPE_EVENT_KEYBOARD_KEY_DOWN : WPE_EVENT_KEYBOARD_KEY_UP,
        v, WPE_INPUT_SOURCE_KEYBOARD, monotonic_ms(), wpe_mods(ev->mods), evdev_code(ev->code), keyval(ev->code, ev->ch));
    wpe_view_event(v, e); wpe_event_unref(e);
}
static void os_drop(void) {
    char *text = malloc(65536); if (!text) return;
    struct wrldwin_clip q = { (uintptr_t)text, 65535, 0 };
    long n = ioctl(winfd, WRLDWIN_DROP_GET, &q);
    if (n <= 0) { free(text); return; }
    if (n > 65535) n = 65535;
    text[n] = 0;
    char **lines = g_strsplit(text, "\n", -1);
    GString *html = g_string_new("<!doctype html><title>Dropped files</title><body style=\"font-family:'Liberation Sans',sans-serif;margin:30px\"><h2>Dropped files</h2><ul>");
    int count = 0;
    for (char **l = lines; *l; l++) {
        g_strstrip(*l);
        if (!**l || **l == '#') continue;
        char *uri = g_str_has_prefix(*l, "file:") ? g_strdup(*l) : g_filename_to_uri(*l, NULL, NULL);
        if (uri) {
            if (!count) load(current(), uri);
            char *esc = g_markup_escape_text(uri, -1);
            g_string_append_printf(html, "<li><a href=\"%s\">%s</a></li>", esc, esc);
            g_free(esc); g_free(uri); count++;
        }
    }
    if (!count) load(current(), "about:blank");
    else if (count > 1) {
        g_string_append(html, "</ul><p>Open a link to load the file in this tab.</p></body>");
        webkit_web_view_load_html(current(), html->str, "about:dropped-files");
    }
    set_status(count == 1 ? "Opened the dropped file." : "Dropped files: choose a link to open one.");
    g_string_free(html, TRUE); g_strfreev(lines); free(text);
}
/* ---------------- clipboard between the page and THE WRLD OS ---------------- */
static void clipboard_copy_cb(GObject *obj, GAsyncResult *res, gpointer data) {
    WebKitWebView *v = WEBKIT_WEB_VIEW(obj);
    GError *err = NULL;
    JSCValue *val = webkit_web_view_evaluate_javascript_finish(v, res, &err);
    if (val) {
        if (jsc_value_is_string(val) && winfd >= 0) {
            char *js = jsc_value_to_string(val);
            if (js && *js) {
                size_t n = strlen(js); if (n > 65535) n = 65535;
                struct wrldwin_clip q = { (uintptr_t)js, (uint32_t)n, 0 };
                ioctl(winfd, WRLDWIN_CLIP_SET, &q);
            }
            g_free(js);
        }
        g_object_unref(val);
    }
    g_clear_error(&err);
    if (GPOINTER_TO_INT(data) && v == current())
        webkit_web_view_evaluate_javascript(v, "document.execCommand('delete')", -1, NULL, NULL, NULL, NULL, NULL);
}
static void page_copy(gboolean cut) {
    WebKitWebView *v = current(); if (!v) return;
    static const char js[] =
        "(function(){var a=document.activeElement;"
        "if(a&&(a.tagName==='INPUT'||a.tagName==='TEXTAREA')&&a.selectionStart!=null&&a.selectionEnd>a.selectionStart)"
        "return a.value.slice(a.selectionStart,a.selectionEnd);"
        "return window.getSelection().toString();})()";
    webkit_web_view_evaluate_javascript(v, js, -1, NULL, NULL, NULL, clipboard_copy_cb, GINT_TO_POINTER(cut ? 1 : 0));
}
static void page_paste(void) {
    WebKitWebView *v = current(); if (!v || winfd < 0) return;
    char *text = malloc(65536); if (!text) return;
    struct wrldwin_clip q = { (uintptr_t)text, 65535, 0 };
    long n = ioctl(winfd, WRLDWIN_CLIP_GET, &q);
    if (n <= 0) { free(text); return; }
    if (n > 65535) n = 65535;
    text[n] = 0;
    char *b64 = g_base64_encode((const guchar *)text, (gsize)n);
    free(text);
    char *js = g_strdup_printf(
        "(function(){var b=atob('%s'),u=new Uint8Array(b.length);for(var i=0;i<b.length;i++)u[i]=b.charCodeAt(i);"
        "var t=new TextDecoder('utf-8').decode(u),a=document.activeElement;if(!a)return;"
        "if(a.tagName==='INPUT'||a.tagName==='TEXTAREA'){var s=a.selectionStart,e=a.selectionEnd;"
        "if(s==null){s=e=a.value.length;}a.value=a.value.slice(0,s)+t+a.value.slice(e);"
        "a.selectionStart=a.selectionEnd=s+t.length;a.dispatchEvent(new Event('input',{bubbles:true}));}"
        "else if(a.isContentEditable){document.execCommand('insertText',false,t);}})()", b64);
    if (js) { webkit_web_view_evaluate_javascript(v, js, -1, NULL, NULL, NULL, NULL, NULL); g_free(js); }
    g_free(b64);
    g_timeout_add(80, query_scroll_timeout, NULL);
}
static void window_event(struct wrldwin_event *ev) {
    switch (ev->type) {
    case WRLDWIN_EV_MOTION:
        pointer_x = ev->x; pointer_y = ev->y;
        if (curtab >= 0 && ev->x >= 0 && ev->x < W - SB_W && ev->y >= content_y() && ev->y < content_y() + content_h())
            page_pointer(WPE_EVENT_POINTER_MOVE, ev->x, ev->y, 0, ev->mods);
        else if (curtab >= 0) page_pointer(WPE_EVENT_POINTER_LEAVE, ev->x, ev->y, 0, ev->mods);
        break;
    case WRLDWIN_EV_LEAVE:
        if (curtab >= 0) page_pointer(WPE_EVENT_POINTER_LEAVE, pointer_x, pointer_y, 0, 0);
        if (hover_url[0] || image_url[0]) {
            hover_url[0] = 0; image_url[0] = 0;
            set_status(NULL);
        }
        break;
    case WRLDWIN_EV_BUTTON_DOWN:
        pointer_x = ev->x; pointer_y = ev->y;
        if (curtab >= 0 && ev->x >= 0 && ev->x < W - SB_W && ev->y >= content_y() && ev->y < content_y() + content_h()) {
            page_pressed = TRUE; page_button = ev->code;
            page_pointer(WPE_EVENT_POINTER_DOWN, ev->x, ev->y, ev->code, ev->mods);
            /* a click can focus a text box inside the page: learn that before the next key press */
            g_timeout_add(60, query_scroll_timeout, NULL);
            g_timeout_add(250, query_scroll_timeout, NULL);
        }
        break;
    case WRLDWIN_EV_BUTTON_UP:
        if (page_pressed) {
            page_pressed = FALSE;
            page_pointer(WPE_EVENT_POINTER_UP, ev->x, ev->y, ev->code ? ev->code : page_button, ev->mods);
        }
        break;
    case WRLDWIN_EV_WHEEL: {
        WPEView *v = current_wpe();
        if (v && ev->x >= 0 && ev->x < W - SB_W && ev->y >= content_y() && ev->y < content_y() + content_h()) {
            tab_t *t = &tabs[curtab];
            double sx = t->vw > 0 ? (double)t->vw / MAX(1, W) : 1.0;
            double sy = t->vh > 0 ? (double)t->vh / MAX(1, content_h()) : 1.0;
            WPEEvent *e = wpe_event_scroll_new(v, WPE_INPUT_SOURCE_MOUSE, monotonic_ms(), wpe_mods(ev->mods), 0, -(int)ev->code,
                                               FALSE, FALSE, ev->x * sx, (ev->y - content_y()) * sy);
            wpe_view_event(v, e); wpe_event_unref(e);
        }
        break;
    }
    case WRLDWIN_EV_KEY_DOWN: case WRLDWIN_EV_KEY_UP: {
        if (ev->type == WRLDWIN_EV_KEY_DOWN && (ev->mods & 2)) {
            uint32_t k = ev->code;
            if (k >= 'A' && k <= 'Z') k += 32;
            if (k == 'c') { page_copy(FALSE); break; }
            if (k == 'x') { page_copy(TRUE); break; }
            if (k == 'v') { page_paste(); break; }
        }
        page_key(ev);
        break;
    }
    case WRLDWIN_EV_RESIZE: {
        struct wrldwin_size sz = { MAX(320, ev->x), MAX(240, ev->y) };
        if (ioctl(winfd, WRLDWIN_RESIZE, &sz) == 0) {
            if (curtab >= 0 && curtab < ntabs) snapshot_win_to_tab(&tabs[curtab]);
            win_live = FALSE;
            munmap(winpx, map_len); W = sz.width; H = sz.height; map_len = (size_t)W * H * 4;
            winpx = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, winfd, 0);
            if (winpx == MAP_FAILED) { running = 0; break; }
            resize_views(); chrome_sync();
        }
        break;
    }
    case WRLDWIN_EV_ACTIVE:
        if (current_wpe()) { if (ev->code) wpe_view_focus_in(current_wpe()); else wpe_view_focus_out(current_wpe()); }
        break;
    case WRLDWIN_EV_CLOSE: running = 0; break;
    case WRLDWIN_EV_DROP: os_drop(); break;
    }
}

/* ---------------- WRLD pages and options ---------------- */
#include "../linux-webkitgtk/wrldweb-search.h"
static void wrld_scheme(WebKitURISchemeRequest *r, gpointer d) {
    (void)d;
    const char *uri = webkit_uri_scheme_request_get_uri(r);
    if (uri && (g_str_has_prefix(uri, "wrld://web") || g_str_has_prefix(uri, "wrld:web"))) {
        char *q = NULL; const char *qs = strchr(uri, '?');
        if (qs) {
            GHashTable *t = g_uri_parse_params(qs + 1, -1, "&", G_URI_PARAMS_WWW_FORM, NULL);
            if (t) { const char *v = g_hash_table_lookup(t, "q"); q = g_strdup(v); g_hash_table_unref(t); }
        }
        wrld_web(r, q); g_free(q); return;
    }
    GInputStream *in = g_memory_input_stream_new_from_data(start_page, strlen(start_page), NULL);
    webkit_uri_scheme_request_finish(r, in, strlen(start_page), "text/html"); g_object_unref(in);
}
static void apply_options(void) {
    const char *f = g_getenv("WRLD_OPTIONS"); char *text = NULL;
    if (!f || !g_file_get_contents(f, &text, NULL, NULL)) return;
    char **lines = g_strsplit(text, "\n", -1);
    for (char **l = lines; *l; l++) {
        char *eq = strchr(*l, '='); if (!eq) continue; *eq = 0;
        const char *k = *l, *v = eq + 1; gboolean on = atoi(v) != 0;
        if (!strcmp(k, "home")) { g_free(home_uri); home_uri = *v && strcmp(v, HOME_URI) && strcmp(v, "wrld://home") ? guess_uri(v) : NULL; }
        else if (!strcmp(k, "javascript")) webkit_settings_set_enable_javascript(wsettings, on);
        else if (!strcmp(k, "images")) webkit_settings_set_auto_load_images(wsettings, on);
        else if (!strcmp(k, "popups")) webkit_settings_set_javascript_can_open_windows_automatically(wsettings, on);
        else if (!strcmp(k, "smooth")) webkit_settings_set_enable_smooth_scrolling(wsettings, on);
        else if (!strcmp(k, "mobile")) mobile_opt = on;
        else if (!strcmp(k, "adblock")) ab_set(on);
        else if (!strcmp(k, "adblock_zero")) ab_set_zero(on);
        else if (!strcmp(k, "cookies")) {
            WebKitCookieAcceptPolicy pol = !strcmp(v, "always") ? WEBKIT_COOKIE_POLICY_ACCEPT_ALWAYS : !strcmp(v, "never") ? WEBKIT_COOKIE_POLICY_ACCEPT_NEVER : WEBKIT_COOKIE_POLICY_ACCEPT_NO_THIRD_PARTY;
            webkit_cookie_manager_set_accept_policy(webkit_network_session_get_cookie_manager(session), pol);
        } else if (!strcmp(k, "proxy") && !cli_proxy) {
            if (*v) {
                char *u = strstr(v, "://") ? g_strdup(v) : g_strconcat("http://", v, NULL);
                const char *local[] = { "localhost", "127.0.0.0/8", NULL };
                WebKitNetworkProxySettings *ps = webkit_network_proxy_settings_new(u, local);
                g_free(web_proxy); web_proxy = g_strdup(u);
                webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_CUSTOM, ps);
                webkit_network_proxy_settings_free(ps); g_free(u);
            } else webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_NO_PROXY, NULL);
        }
    }
    g_strfreev(lines); g_free(text);
    if (current()) {
        const char *u = webkit_web_view_get_uri(current());
        set_tab_mobile(current(), wants_mobile(u));
        apply_ua(u);
        resize_views();
    }
    invalidate();
}
static void process_command(char *line) {
    if (!line || !*line) return;
    if (line[0] == '@') line++;
    if (!strncmp(line, "wrld:options", 12)) { apply_options(); if (ab_on) ab_load(); set_status("Internet Options changed."); chrome_sync(); return; }
    if (!strncmp(line, "wrld:clear-data", 15)) { do_action(A_CLEAR, NULL); return; }
    if (!strncmp(line, "navigate:", 9)) {
        char *u = guess_uri(line + 9); load(current(), u); g_free(u);
    } else if (!strncmp(line, "newtaburl:", 10)) {
        char *u = guess_uri(line + 10); new_tab(u, NULL, TRUE); g_free(u);
    } else if (!strncmp(line, "search:", 7)) {
        go_search_text(line + 7);
    } else if (!strcmp(line, "back")) do_action(A_BACK, NULL);
    else if (!strcmp(line, "forward")) do_action(A_FORWARD, NULL);
    else if (!strcmp(line, "reload")) do_action(A_RELOAD, NULL);
    else if (!strcmp(line, "stop")) do_action(A_STOP, NULL);
    else if (!strcmp(line, "home")) do_action(A_HOME, NULL);
    else if (!strcmp(line, "newtab")) new_tab(HOME(), NULL, TRUE);
    else if (!strcmp(line, "closetab")) { if (curtab >= 0 && curtab < ntabs) close_tab(tabs[curtab].view); }
    else if (!strncmp(line, "closetab:", 9)) { int i = atoi(line + 9); if (i >= 0 && i < ntabs) close_tab(tabs[i].view); }
    else if (!strncmp(line, "tab:", 4)) { select_tab(atoi(line + 4)); }
    else if (!strcmp(line, "nexttab")) { if (ntabs > 1) select_tab((curtab + 1) % ntabs); }
    else if (!strcmp(line, "prevtab")) { if (ntabs > 1) select_tab((curtab + ntabs - 1) % ntabs); }
    else if (!strcmp(line, "zoomin")) zoom(1.1);
    else if (!strcmp(line, "zoomout")) zoom(1 / 1.1);
    else if (!strcmp(line, "zoomreset")) zoom(0);
    else if (!strcmp(line, "mobile")) do_action(A_MOBILE, NULL);
    else if (!strcmp(line, "wait")) { set_status("Waiting for the page..."); }
    else if (!strcmp(line, "reloadpage")) {
        WebKitWebView *v = current();
        if (v) { const char *u = webkit_web_view_get_uri(v); char *dup = g_strdup(u && *u ? u : HOME()); webkit_web_view_terminate_web_process(v); load(v, dup); g_free(dup); }
    }
    else if (!strcmp(line, "clear")) do_action(A_CLEAR, NULL);
    else if (!strcmp(line, "about")) do_action(A_ABOUT, NULL);
    else if (!strcmp(line, "downloadpage")) do_action(A_DOWNLOAD_PAGE, NULL);
    else if (!strncmp(line, "download:", 9)) { WebKitWebView *v = current(); if (v) webkit_web_view_download_uri(v, line + 9); }
    else if (!strcmp(line, "findopen")) { find_open = TRUE; resize_views(); }
    else if (!strcmp(line, "findclose")) show_find(FALSE);
    else if (!strncmp(line, "find:", 5)) { snprintf(find_text, sizeof find_text, "%s", line + 5); find_open = TRUE; find_now(FALSE); resize_views(); }
    else if (!strcmp(line, "findnext")) find_now(FALSE);
    else if (!strcmp(line, "findprev")) find_now(TRUE);
    else if (!strncmp(line, "dl:", 3)) dl_choose(atoi(line + 3));
    else if (!strcmp(line, "dlopen")) dl_open_file();
    else if (!strcmp(line, "dlfolder")) dl_open_folder();
    else if (!strcmp(line, "dlclose")) dl_close_dialog();
    else if (!strncmp(line, "dlautoclose:", 12)) dl_set_autoclose(atoi(line + 12));
    else if (!strncmp(line, "scroll:", 7)) scroll_to(atoi(line + 7));
    else if (!strncmp(line, "load:", 5)) { char *u = guess_uri(line + 5); load(current(), u); g_free(u); }
    else if (!strcmp(line, "exit")) running = 0;
    else { char *u = guess_uri(*line ? line : HOME()); if (u) { new_tab(u, NULL, TRUE); g_free(u); } }
    chrome_sync();
}
static gboolean poll_requests(gpointer d) {
    (void)d;
    if (shutting_down) return G_SOURCE_REMOVE;
    if (!request_file) return G_SOURCE_REMOVE;
    char *text = NULL; gsize len = 0;
    if (g_file_get_contents(request_file, &text, &len, NULL) && len) {
        g_file_set_contents(request_file, "", 0, NULL);
        char **lines = g_strsplit(text, "\n", -1);
        for (char **l = lines; *l; l++) {
            if (l[1] == NULL && !**l) break;
            g_strstrip(*l);
            if (!**l) continue;
            if (!strcmp(*l, "wrld:options")) { apply_options(); if (ab_on) ab_load(); set_status("Internet Options changed."); continue; }
            if (!strcmp(*l, "wrld:clear-data")) { do_action(A_CLEAR, NULL); continue; }
            process_command(*l);
        }
        g_strfreev(lines);
    }
    g_free(text);
    dl_tick();
    static gint64 next_metrics;
    gint64 now = g_get_monotonic_time();
    if (now >= next_metrics) {
        next_metrics = now + 200000;       /* scroll metrics and chrome state about 5 times a second */
        query_scroll();
        chrome_sync();
    }
    return G_SOURCE_CONTINUE;
}

/* ---------------- startup ---------------- */
static int map_window(void) {
    winpx = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, winfd, 0);
    return winpx != MAP_FAILED;
}
int main(int argc, char **argv) {
    const char *start = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--proxy") && i + 1 < argc) { cli_proxy = TRUE; }
        else if (argv[i][0] != '-') start = argv[i];
    }
    request_file = g_getenv("WRLD_REQUEST");
    const char *nic = g_getenv("WRLD_NETWORK_PRESENT");
    no_supported_nic = nic && !atoi(nic);
    g_setenv("WPE_PLATFORM", "headless", 0);
    g_setenv("WEBKIT_DMABUF_RENDERER_FORCE_SHM", "1", 0);
    g_setenv("WEBKIT_SKIA_ENABLE_CPU_RENDERING", "1", 0);
    g_setenv("WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS", "1", 0);
    g_setenv("ORC_CODE", "backup", 0);
    g_setenv("GST_DEBUG", "2", 0);
    g_setenv("GST_DEBUG_NO_COLOR", "1", 0);
    if (!g_getenv("WRLDWEB_LOG_CONSOLE")) {
        g_mkdir_with_parents("/mnt/c/WRLD/Temp", 0755);
        int lf = open(LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lf >= 0) { dup2(lf, 2); close(lf); }
    }
    winfd = open("/dev/wrld/window", O_RDWR | O_CLOEXEC);
    if (winfd < 0) { perror("wrldweb: /dev/wrld/window"); return 1; }
    struct wrldwin_create wc = { W, H, WRLDWIN_RESIZABLE | WRLDWIN_NATIVE_CHROME, APP_NAME };
    if (ioctl(winfd, WRLDWIN_CREATE, &wc)) { perror("wrldweb: create window"); return 1; }
    map_len = (size_t)W * H * 4;
    if (!map_window()) { perror("wrldweb: mmap"); return 1; }

    /* Create the headless WPE display before any WebKit object so WebKit's
     * SystemSettingsManagerProxy reads this display's settings (and so the
     * classic-scrollbar override below is in place for the first page). */
    display = wpe_display_headless_new();
    GError *error = NULL;
    if (!display || !wpe_display_connect(display, &error)) {
        g_printerr("wrldweb: cannot open WPE headless display: %s\n", error ? error->message : "not available");
        return 1;
    }
    wpe_display_set_primary(display);
    /* WPE's headless platform defaults to overlay scrollbars, which stay hidden
     * until a gesture and are not visible in this drawn window.  Use classic
     * always-visible page scrollbars so long pages and inner scrollers (for
     * example YouTube comments) have a scroll bar. */
    {
        WPESettings *ps = wpe_display_get_settings(display);
        if (ps) {
            GError *se = NULL;
            if (!wpe_settings_set_boolean(ps, WPE_SETTING_OVERLAY_SCROLLBARS, FALSE,
                    WPE_SETTINGS_SOURCE_APPLICATION, &se)) {
                g_printerr("wrldweb: cannot disable overlay scrollbars: %s\n", se ? se->message : "error");
            }
            g_clear_error(&se);
        }
    }
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    guint64 total_mb = pages > 0 && psz > 0 ? (guint64)pages * psz / (1024 * 1024) : 1024;
    guint limit = (guint)MIN(MAX(total_mb / 4, 256), 1024);
    WebKitMemoryPressureSettings *mp = webkit_memory_pressure_settings_new();
    webkit_memory_pressure_settings_set_memory_limit(mp, limit);
    webkit_memory_pressure_settings_set_strict_threshold(mp, 0.75);
    webkit_memory_pressure_settings_set_conservative_threshold(mp, 0.5);
    webkit_memory_pressure_settings_set_poll_interval(mp, 5.0);
    webkit_network_session_set_memory_pressure_settings(mp);
    wctx = WEBKIT_WEB_CONTEXT(g_object_new(WEBKIT_TYPE_WEB_CONTEXT, "memory-pressure-settings", mp, NULL));
    webkit_memory_pressure_settings_free(mp);
    /* The low-memory model does not retain whole documents or a back/forward page cache. */
    webkit_web_context_set_cache_model(wctx, WEBKIT_CACHE_MODEL_DOCUMENT_VIEWER);
    g_print("wrldweb: WPE WebKit %u.%u.%u, %" G_GUINT64_FORMAT " MB system RAM, %u MB process limit, native SHM frontend",
        webkit_get_major_version(), webkit_get_minor_version(), webkit_get_micro_version(), total_mb, limit);
    g_print("wrldweb: WebKit's own messages go to %s\n", LOG_PATH);

    const char *prof = g_getenv("WRLD_PROFILE");
    char *data = prof ? g_strdup(prof) : g_build_filename(g_get_home_dir(), ".wrldweb", NULL);
    g_mkdir_with_parents(data, 0755);
    if (g_file_test(data, G_FILE_TEST_IS_DIR) && access(data, W_OK) == 0) {
        /* Download buffers can be tens of megabytes; the RAM-backed /tmp is too small. */
        g_mkdir_with_parents("/mnt/c/WRLD/Temp/wrldweb-cache", 0755);
        session = webkit_network_session_new(data, "/mnt/c/WRLD/Temp/wrldweb-cache");
        char *cookies = g_build_filename(data, "cookies.txt", NULL);
        webkit_cookie_manager_set_persistent_storage(webkit_network_session_get_cookie_manager(session), cookies, WEBKIT_COOKIE_PERSISTENT_STORAGE_TEXT);
        g_free(cookies);
    } else session = webkit_network_session_new_ephemeral();
    g_free(data);
    const char *dldir = g_getenv("WRLD_DOWNLOADS");
    downloads_dir = dldir && *dldir ? g_strdup(dldir) : g_build_filename(g_get_home_dir(), "Downloads", NULL);
    g_signal_connect(session, "download-started", G_CALLBACK(on_download), NULL);
    const char *proxy = g_getenv("WRLD_PROXY");
    for (int i = 1; i < argc - 1; i++) if (!strcmp(argv[i], "--proxy")) proxy = argv[i + 1];
    if (proxy) {
        cli_proxy = TRUE;
        const char *local[] = { "localhost", "127.0.0.0/8", NULL };
        WebKitNetworkProxySettings *ps = webkit_network_proxy_settings_new(proxy, local);
        g_free(web_proxy); web_proxy = g_strdup(proxy);
        webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_CUSTOM, ps);
        webkit_network_proxy_settings_free(ps);
    }
    webkit_web_context_register_uri_scheme(wctx, "wrld", wrld_scheme, NULL, NULL);
    webkit_security_manager_register_uri_scheme_as_local(webkit_web_context_get_security_manager(wctx), "wrld");
    wsettings = webkit_settings_new();
    default_ua = g_strdup(webkit_settings_get_user_agent(wsettings));
    webkit_settings_set_enable_smooth_scrolling(wsettings, FALSE);
    webkit_settings_set_enable_developer_extras(wsettings, FALSE);
    webkit_settings_set_enable_webgl(wsettings, FALSE);
    webkit_settings_set_enable_2d_canvas_acceleration(wsettings, FALSE);
    ab_init();
    WebKitUserScript *mobile_shim = webkit_user_script_new(mobile_shim_js, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    webkit_user_content_manager_add_script(ucm, mobile_shim);
    webkit_user_script_unref(mobile_shim);
    WebKitUserStyleSheet *scroll_sheet = webkit_user_style_sheet_new(scrollbar_css,
        WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, WEBKIT_USER_STYLE_LEVEL_USER, NULL, NULL);
    webkit_user_content_manager_add_style_sheet(ucm, scroll_sheet);
    webkit_user_style_sheet_unref(scroll_sheet);
    apply_options(); dl_init();
    /* WPE_AVAILABLE_INPUT_DEVICE_TOUCHSCREEN is deliberately not asked for: with it declared, the
       web process aborts on ordinary pages (en.wikipedia.org included) under the headless
       platform. The phone user agent below is what actually gets the phone pages. */
    { char *u = start && *start ? guess_uri(start) : g_strdup(HOME()); new_tab(u, NULL, TRUE); g_free(u); }
    resize_views(); chrome_sync();
    g_timeout_add(60, poll_requests, NULL);

    GMainContext *ctx = g_main_context_default();
    while (running) {
        while (g_main_context_iteration(ctx, FALSE)) {}
        if (dirty) draw_frame();
        struct pollfd pf = { winfd, POLLIN, 0 };
        int pr = poll(&pf, 1, dirty ? 0 : 16);
        if (pr > 0 && (pf.revents & POLLIN)) {
            struct wrldwin_event ev[32]; ssize_t n = read(winfd, ev, sizeof ev);
            if (n == 0) break;
            if (n > 0) for (int i = 0; i < (int)(n / sizeof ev[0]); i++) window_event(&ev[i]);
        }
    }
    /* Close the WebKit engine deliberately: terminate the web processes, drain
     * pending IPC, drop every view and the context/session/display references,
     * and drain once more. Merely returning from main can leave WebKit's helper
     * processes and their shared buffers alive for a while. */
    shutting_down = 1;
    for (int i = 0; i < ntabs; i++) if (tabs[i].view) webkit_web_view_terminate_web_process(tabs[i].view);
    for (int i = 0; i < 16; i++) if (!g_main_context_iteration(NULL, FALSE)) break;
    for (int i = 0; i < ntabs; i++) {
        if (tabs[i].view) { g_object_unref(tabs[i].view); tabs[i].view = NULL; }
        free(tabs[i].pixels); tabs[i].pixels = NULL;
    }
    ntabs = 0; curtab = -1;
    for (int i = 0; i < MAX_DL; i++) if (downloads[i].used) dl_release(&downloads[i]);
    for (int i = 0; i < 16; i++) if (!g_main_context_iteration(NULL, FALSE)) break;
    if (wctx) { g_object_unref(wctx); wctx = NULL; }
    if (session) { g_object_unref(session); session = NULL; }
    if (wsettings) { g_object_unref(wsettings); wsettings = NULL; }
    if (display) { g_object_unref(display); display = NULL; }
    for (int i = 0; i < 16; i++) if (!g_main_context_iteration(NULL, FALSE)) break;
    g_free(default_ua); default_ua = NULL;
    g_free(downloads_dir); downloads_dir = NULL; g_free(home_uri); home_uri = NULL;
    close(winfd);
    return 0;
}
