/* The ad blocker for the WebKit browser (included by wrldweb.c).
 *  - WebKit's content blocker (GTK): requests to the ad and tracking servers and paths from
 *    /usr/share/wrld/adblock.json (tools/gen_adblock_rules.py, the same lists as The WRLD
 *    Browser's own blocker) plus the user's C:\WRLD\adblock.txt are blocked; elements that
 *    hold ads are hidden. "@@example.org" in the user's list allows a site.
 *  - On WPE WebKit (where WebKit 2.54 asserts in its content-rule serializer, so content
 *    filters are disabled) network blocking is done through the WRLD OS /etc/hosts file:
 *    the built-in host list from /usr/share/wrld/adblock-hosts.txt plus the user's
 *    C:\WRLD\adblock.txt are written as "0.0.0.0 <host>" entries (localhost-only when the
 *    blocker is off). This is only done inside WRLD OS, never on a real Linux host. WRLD OS
 *    itself also writes the same file from src/apps/webkit.c when Internet Options change.
 *  - Every engine gets an injected user script (document start, all frames) that hides ad
 *    elements with CSS selectors generated from the same lists plus the user's ##.class /
 *    ###id rules, and removes matching nodes, ad iframes and ad scripts as the page changes
 *    (MutationObserver). With zero tolerance
 *    mode on (the default, "adblock_zero" in the options file) it also removes elements
 *    whose class/id names ads or sponsors and sub-resources on hosts with ad/tracker labels
 *    or tracking query parameters.
 *  - On YouTube a page script takes the ads out of the player's data before the player reads
 *    them (the way uBlock Origin does), skips any ad that still starts, and removes the
 *    "ad blockers are not allowed" dialog, resuming the video it paused.
 * Internet Options' "Block advertisements and trackers" and "Zero tolerance mode" turn all
 * of it on and off. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define ADBLOCK_RULES "/usr/share/wrld/adblock.json"
#define ADBLOCK_USER "/mnt/c/WRLD/adblock.txt"
#define ADBLOCK_HOSTS_LIST "/usr/share/wrld/adblock-hosts.txt"
#define ADBLOCK_HOSTS_FILE "/etc/hosts"
/* Keep the injected hider script small: user hide rules are capped in count and name length. */
#define AB_USER_HIDE_MAX 64
#define AB_USER_HIDE_NAME_MAX 64

static WebKitUserContentManager *ucm;          /* shared by every tab */
static WebKitUserScript *ab_script;
static WebKitUserScript *ab_hide_script;
static gboolean ab_on = TRUE, ab_zero = TRUE;
#ifndef WRLDWEB_WPE
static WebKitUserContentFilterStore *ab_store;
static WebKitUserContentFilter *ab_filter;
static gboolean ab_applied;
#endif

static void json_str(GString *s, const char *t) {
    g_string_append_c(s, '"');
    for (; *t; t++) {
        if (*t == '"' || *t == '\\') g_string_append_c(s, '\\');
        if (*t == '\n') { g_string_append(s, "\\n"); continue; }
        if (*t == '\r') { g_string_append(s, "\\r"); continue; }
        if (*t == '\t') { g_string_append(s, "\\t"); continue; }
        g_string_append_c(s, *t);
    }
    g_string_append_c(s, '"');
}

static const char ab_youtube_js[] =
"(() => {\n"
"  if (window.__wrldAdblock) return; window.__wrldAdblock = true;\n"
"  const AD_KEYS = ['adPlacements', 'adSlots', 'playerAds', 'adBreakHeartbeatParams', 'adParams', 'adBreakParams'];\n"
"  const prune = (o, depth) => {\n"
"    if (!o || typeof o !== 'object' || depth > 4) return o;\n"
"    for (const k of AD_KEYS) if (k in o) delete o[k];\n"
"    if (o.auxiliaries && o.auxiliaries.enforcementMessageViewModel) delete o.auxiliaries.enforcementMessageViewModel;\n"
"    if (o.playerResponse) prune(o.playerResponse, depth + 1);\n"
"    if (o.response) prune(o.response, depth + 1);\n"
"    if (Array.isArray(o.onResponseReceivedEndpoints)) o.onResponseReceivedEndpoints.forEach(e => prune(e, depth + 1));\n"
"    return o;\n"
"  };\n"
"  /* the player's data arrives as page variables, through JSON.parse and through fetch() */\n"
"  const parse = JSON.parse;\n"
"  JSON.parse = function (text, reviver) { const r = parse.call(this, text, reviver); try { prune(r, 0); } catch (e) {} return r; };\n"
"  const rjson = Response.prototype.json;\n"
"  Response.prototype.json = function () { return rjson.call(this).then(r => { try { prune(r, 0); } catch (e) {} return r; }); };\n"
"  for (const name of ['ytInitialPlayerResponse', 'ytInitialData']) {\n"
"    let v;\n"
"    try { Object.defineProperty(window, name, { configurable: true, get() { return v; }, set(x) { v = prune(x, 0); } }); } catch (e) {}\n"
"  }\n"
"  /* an ad that still starts is run to its end at once, muted; the warning dialog goes */\n"
"  setInterval(() => {\n"
"    const ad = document.querySelector('.ad-showing video, .ad-interrupting video');\n"
"    if (ad && isFinite(ad.duration) && ad.duration > 0) { ad.muted = true; ad.currentTime = ad.duration; }\n"
"    const skip = document.querySelector('.ytp-ad-skip-button, .ytp-ad-skip-button-modern, .ytp-skip-ad-button, button[id^=\"skip-button\"]');\n"
"    if (skip) skip.click();\n"
"    const warn = document.querySelector('ytd-enforcement-message-view-model');\n"
"    if (warn) {\n"
"      const box = warn.closest('tp-yt-paper-dialog') || warn;\n"
"      box.remove();\n"
"      document.querySelectorAll('tp-yt-iron-overlay-backdrop').forEach(b => b.remove());\n"
"      document.body && (document.body.style.overflow = '');\n"
"      const v = document.querySelector('#movie_player video');\n"
"      if (v && v.paused) v.play().catch(() => {});\n"
"    }\n"
"  }, 400);\n"
"})();\n";

/* ---- the general element hider (both WPE and GTK; WPE has no css-display-none filter) ---- */
static const char *const ab_hide_names[] = {
    "ad", "ads", "adv", "advert", "adverts", "advertisement", "advertisements", "advertising",
    "advertiser", "advertorial", "ad-banner", "ad-banner-container", "ad-container", "ad-container-wrapper",
    "ad-slot", "ad_slot", "ad-slot-container", "ad-slot-wrapper", "ad-unit", "ad_unit", "ad-wrapper",
    "ad_wrapper", "ad-box", "ad_box", "ad_banner", "ad_container", "adbox", "adbanner", "adsbygoogle",
    "adsbox", "ads-container", "ads-banner", "ads-wrapper", "ads-leaderboard", "ads-sidebar",
    "ad-leaderboard", "leaderboard-ad", "banner-ad", "banner_ad", "banner-ads", "banner_ads",
    "banner-ad-container", "sidebar-ad", "sidebar-ad-container", "top-ad", "bottom-ad", "sticky-ad",
    "floating-ad", "popup-ad", "interstitial-ad", "video-ad", "video-ads", "in-article-ad", "inline-ad",
    "article-ad", "content-ad", "comment-ad", "footer-ad", "header-ad", "masthead-ad", "right-ad",
    "left-ad", "rail-ad", "ad-rail", "ad-zone", "adzone", "ad-space", "adspace", "adspot", "ad-spot",
    "ad-tile", "ad-card", "ad-item", "ad-row", "ad-wrap", "ad-overlay", "ad-sticky", "ad-holder",
    "ads-holder", "ad-placement", "ad_placement", "adplacement", "ad-placeholder", "ad_placeholder",
    "adplaceholder", "sponsored", "sponsored-content", "sponsored-post", "sponsored-item", "sponsored-ad",
    "sponsored-links", "sponsored-links-container", "sponsor", "sponsor-ad", "sponsor-box", "sponsor-slot",
    "sponsor-ads", "dfp-ad", "dfp-slot", "gpt-ad", "gpt-slot", "google-ad", "google-ads",
    "google-ad-container", "google-ads-container", "google-ad-slot", "google_ads", "googleads", "adsense",
    "adsense-container", "native-ad", "native_ad", "nativead", "native-ads", "native-ad-container",
    "outbrain", "outbrain-widget", "outbrain_widget", "ob-widget", "taboola", "trc_related_container",
    "trc_rbox", "trc_rbox_container", "trc_spotlight", "mgid", "mgid-widget", "revcontent", "zergnet",
    "adthrive-ad", NULL
};
static const char *const ab_hide_prefixes[] = {
    "div-gpt-ad", "google_ads_", "google_ads", "google-ad-", "ad-slot-", "adslot", "ad-banner-",
    "ad-container-", "ad-wrapper-", "ad-unit-", "ad-box-", "ad-placeholder-", "ad-placement-",
    "adzone-", "ad-zone-", "ads-", "advert", "dfp-ad-", "gpt-ad-", "native-ad-", "sidebar-ad-",
    "banner-ad-", "sponsor-", "sponsored-", "taboola-", "taboola_", "outbrain-", "trc_", "ezoic-ad",
    "mgid-", "revcontent-", "zergnet-", NULL
};
static const char *const ab_hide_extra[] = {
    "ins.adsbygoogle", "iframe[src*=\"doubleclick.net\" i]", "iframe[src*=\"googlesyndication.com\" i]",
    "iframe[src*=\"amazon-adsystem.com\" i]", "iframe[src*=\"taboola.com\" i]", "iframe[src*=\"outbrain.com\" i]",
    "iframe[src*=\"adnxs.com\" i]", "iframe[src*=\"criteo.\" i]", "iframe[src*=\"pubmatic.com\" i]",
    "iframe[src*=\"adsrvr.org\" i]", "iframe[src*=\"casalemedia.com\" i]", "iframe[src*=\"openx.net\" i]",
    "iframe[id^=\"google_ads_iframe\" i]", "div[data-ad-slot]", "[data-google-query-id]",
    "a[href*=\"doubleclick.net/\" i]", "script[src*=\"adsbygoogle.js\" i]", "script[src*=\"googlesyndication.com\" i]",
    "script[src*=\"doubleclick.net\" i]", "script[src*=\"amazon-adsystem.com\" i]", "script[src*=\"taboola.com\" i]",
    "script[src*=\"outbrain.com\" i]", "script[src*=\"adnxs.com\" i]", "amp-ad", "amp-embed[type=\"taboola\"]",
    "ytd-ad-slot-renderer", "ytd-in-feed-ad-layout-renderer", "ytd-banner-promo-renderer",
    "ytd-statement-banner-renderer", "ytd-promoted-sparkles-web-renderer",
    "ytd-promoted-sparkles-text-search-renderer", "ytd-display-ad-renderer",
    "ytd-compact-promoted-video-renderer", "ytd-promoted-video-renderer", "ytd-search-pyv-renderer",
    "ytd-video-masthead-ad-v3-renderer", "ytd-primetime-promo-renderer", "ytd-merch-shelf-renderer",
    "ytd-engagement-panel-section-list-renderer[target-id=\"engagement-panel-ads\"]", "#player-ads",
    "#masthead-ad", ".ytp-ad-overlay-container", ".ytp-ad-message-container", ".ytd-ad-slot-renderer",
    "ytd-enforcement-message-view-model", NULL
};
static const char *const ab_hide_zero_extra[] = {
    "[class*=\"advert\" i]", "[id*=\"advert\" i]", "[class*=\"sponsor\" i]", "[id*=\"sponsor\" i]",
    "[class*=\"adsbygoogle\" i]", "[id*=\"adsbygoogle\" i]", "[class*=\"affiliate\" i]", "[id*=\"affiliate\" i]",
    "[class*=\"popunder\" i]", "[id*=\"popunder\" i]", "[class*=\"ad-slot\" i]", "[id*=\"ad-slot\" i]",
    "[class*=\"ad_unit\" i]", "[class*=\"ad-unit\" i]", "[class*=\"ad-container\" i]",
    "[class*=\"ad-wrapper\" i]", "[class*=\"ad-banner\" i]", "[class*=\"ad_banner\" i]", "[class*=\"adsbox\" i]",
    "[class*=\"taboola\" i]", "[class*=\"outbrain\" i]", "[class*=\"trc_\" i]", "[class*=\"tracking-pixel\" i]",
    "[id*=\"tracking-pixel\" i]", "[class*=\"mgid\" i]", "[class*=\"zergnet\" i]",
    "[data-ad]", "[data-ad-slot]", "[data-ad-client]", "[data-ad-unit]", "[data-ad-format]",
    "[data-advertisement]", "[data-ad-region]", "[aria-label*=\"advert\" i]", "[aria-label*=\"sponsor\" i]",
    "iframe[src*=\"adsterra.com\" i]", "iframe[src*=\"propellerads.com\" i]", "iframe[src*=\"popads.net\" i]",
    "script[src*=\"fbevents.js\" i]", "script[src*=\"prebid\" i]", "script[src*=\"criteo\" i]",
    "script[src*=\"hotjar\" i]", "script[src*=\"googletagmanager.com\" i]", "script[id^=\"google_ads\" i]",
    "img[src*=\"doubleclick.net\" i]", "img[src*=\"adnxs.com\" i]", "img[src*=\"criteo\" i]",
    NULL
};
static void ab_sel_add(GString *s, const char *sel) {
    if (!sel || !*sel) return;
    if (s->len) g_string_append_c(s, ',');
    g_string_append(s, sel);
}
/* The user's own ##.class / ###id rules from C:\WRLD\adblock.txt (validated to simple
 * class/id names so they cannot break the whole selector list). Used by the injected
 * hider on both WPE and GTK, not only by the GTK content filter. */
static int ab_add_user_hide_selectors(GString *s) {
    char *text = NULL;
    if (!g_file_get_contents(ADBLOCK_USER, &text, NULL, NULL)) return 0;
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    char **lines = g_strsplit_set(text, "\r\n", -1);
    int added = 0;
    for (char **l = lines; *l && added < AB_USER_HIDE_MAX; l++) {
        char *t = g_strstrip(*l);
        if (!*t || *t == ';' || *t == '!') continue;
        if (t[0] == '#' && t[1] == '#' && (t[2] == '.' || t[2] == '#') && t[3]) {
            const char *name = t + 3;
            size_t n = strlen(name);
            if (!n || n > AB_USER_HIDE_NAME_MAX) continue;
            gboolean ok = TRUE;
            for (size_t i = 0; i < n; i++) {
                unsigned char c = (unsigned char)name[i];
                if (!(g_ascii_isalnum(c) || c == '_' || c == '-')) { ok = FALSE; break; }
            }
            if (!ok) continue;
            char *key = g_strdup_printf("%c%s", t[2], name);
            if (!g_hash_table_contains(seen, key)) {
                g_hash_table_add(seen, key);
                if (s->len) g_string_append_c(s, ',');
                if (t[2] == '.') g_string_append_printf(s, "[class~=\"%s\" i]", name);
                else g_string_append_printf(s, "[id=\"%s\" i]", name);
                added++;
            } else g_free(key);
            continue;
        }
        if (*t == '#') continue;
    }
    g_strfreev(lines); g_free(text); g_hash_table_destroy(seen);
    return added;
}
static char *ab_build_selectors(void) {
    GString *s = g_string_new(NULL);
    for (int i = 0; ab_hide_names[i]; i++) {
        if (s->len) g_string_append_c(s, ',');
        g_string_append_printf(s, "[class~=\"%s\" i],[id~=\"%s\" i]", ab_hide_names[i], ab_hide_names[i]);
    }
    for (int i = 0; ab_hide_prefixes[i]; i++) {
        if (s->len) g_string_append_c(s, ',');
        g_string_append_printf(s, "[class^=\"%s\" i],[id^=\"%s\" i]", ab_hide_prefixes[i], ab_hide_prefixes[i]);
    }
    for (int i = 0; ab_hide_extra[i]; i++) ab_sel_add(s, ab_hide_extra[i]);
    if (ab_zero) for (int i = 0; ab_hide_zero_extra[i]; i++) ab_sel_add(s, ab_hide_zero_extra[i]);
    ab_add_user_hide_selectors(s);
    return g_string_free(s, FALSE);
}
static const char ab_hide_js_body[] =
"  const inject = () => {\n"
"    if (document.getElementById('__wrld_ab_css')) return;\n"
"    const root = document.head || document.documentElement;\n"
"    if (!root) return;\n"
"    const s = document.createElement('style'); s.id = '__wrld_ab_css'; s.textContent = CSS;\n"
"    root.appendChild(s);\n"
"  };\n"
"  inject();\n"
"  document.addEventListener('DOMContentLoaded', inject, { once: true });\n"
"  const BAD = ['IFRAME', 'SCRIPT', 'INS', 'IMG', 'EMBED', 'OBJECT'];\n"
"  const LABELS = ['ad','ads','adserver','adservers','adservice','adservices','adserving','adclick','adtrack',"
"'adtracker','adtrackers','adtech','adnetwork','adnetworks','adx','adsystem','adsystems','advert','adverts',"
"'advertising','advertisement','sponsor','sponsors','sponsored','promo','promos','affiliate','affiliates',"
"'tracker','trackers','tracking','track','analytics','telemetry','metrics','pixel','pixels','beacon','beacons',"
"'popads','popunder','popunders'];\n"
"  const urlBad = (u) => {\n"
"    try {\n"
"      const x = new URL(u, location.href), h = x.hostname.toLowerCase();\n"
"      if (!h || h === location.hostname.toLowerCase()) return false;\n"
"      if (h.split('.').slice(0, -1).some(l => LABELS.indexOf(l) >= 0)) return true;\n"
"      const q = x.search || '';\n"
"      if (/(^|[?&;])(utm_[a-z0-9_]+|gclid|dclid|gbraid|wbraid|fbclid|msclkid|yclid|mc_eid|igshid|ttclid|twclid|vero_id|wickedid)=/i.test(q)) return true;\n"
"    } catch (e) {}\n"
"    return false;\n"
"  };\n"
"  const attr = (el) => el.getAttribute('src') || el.getAttribute('data-src') || el.getAttribute('href') || '';\n"
"  const hit = (el) => {\n"
"    if (!el || el.nodeType !== 1) return false;\n"
"    let m = false;\n"
"    try { m = el.matches(SEL); } catch (e) {}\n"
"    if (m) return true;\n"
"    if (!ZERO || BAD.indexOf(el.tagName) < 0) return false;\n"
"    const u = attr(el); if (!u) return false;\n"
"    return urlBad(u);\n"
"  };\n"
"  const sweep = (root) => {\n"
"    if (!root || root.nodeType !== 1) return;\n"
"    if (hit(root)) { root.remove(); return; }\n"
"    const found = [];\n"
"    try { root.querySelectorAll(SEL).forEach(n => found.push(n)); } catch (e) {}\n"
"    if (ZERO) {\n"
"      try { root.querySelectorAll('iframe,script,ins,img,embed,object').forEach(n => { const u = attr(n); if (u && urlBad(u)) found.push(n); }); } catch (e) {}\n"
"    }\n"
"    for (const n of found) n.remove();\n"
"  };\n"
"  const obs = new MutationObserver((muts) => {\n"
"    let changed = false;\n"
"    for (const mut of muts) {\n"
"      if (mut.type === 'attributes') {\n"
"        if (mut.target && mut.target.nodeType === 1 && hit(mut.target)) mut.target.remove();\n"
"        continue;\n"
"      }\n"
"      for (const n of mut.addedNodes) if (n.nodeType === 1) sweep(n);\n"
"      changed = true;\n"
"    }\n"
"    if (changed) inject();\n"
"  });\n"
"  let started = false;\n"
"  const start = () => {\n"
"    if (started) return; started = true;\n"
"    const root = document.documentElement || document;\n"
"    try { obs.observe(root, { childList: true, subtree: true, attributes: true, attributeFilter: ['class', 'id', 'src'] }); } catch (e) {}\n"
"    inject();\n"
"    sweep(document.documentElement || document);\n"
"  };\n"
"  if (document.documentElement) start();\n"
"  else document.addEventListener('readystatechange', start, { once: true });\n";
static char *ab_build_hide_js(void) {
    char *sel = ab_build_selectors();
    GString *css = g_string_new(NULL);
    g_string_append_printf(css, "%s{display:none !important}\n", sel);
    GString *js = g_string_new(NULL);
    g_string_append(js, "(() => {\n  if (window.__wrldHideAds) return; window.__wrldHideAds = true;\n  const ZERO = ");
    g_string_append(js, ab_zero ? "true" : "false");
    g_string_append(js, ";\n  const SEL = ");
    json_str(js, sel);
    g_string_append(js, ";\n  const CSS = ");
    json_str(js, css->str);
    g_string_append(js, ";\n");
    g_string_append(js, ab_hide_js_body);
    g_string_append(js, "})();\n");
    g_free(sel);
    g_string_free(css, TRUE);
    return g_string_free(js, FALSE);
}

/* ---- network blocking through the WRLD OS /etc/hosts file ---- */
static gboolean ab_host_ok(const char *h) {
    if (!h || !*h) return FALSE;
    size_t n = strlen(h);
    if (n > 253) return FALSE;
    if (!strcmp(h, "localhost") || !strcmp(h, "localhost.localdomain") || !strcmp(h, "127.0.0.1") || !strcmp(h, "::1")) return FALSE;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)h[i];
        if (!(g_ascii_isalnum(c) || c == '.' || c == '-' || c == '_')) return FALSE;
    }
    return TRUE;
}
static gboolean ab_host_allowed(const char *host, GPtrArray *allows) {
    size_t hl = strlen(host);
    for (guint i = 0; i < allows->len; i++) {
        const char *r = g_ptr_array_index(allows, i);
        size_t rl = strlen(r);
        if (rl && hl >= rl && !g_ascii_strcasecmp(host + hl - rl, r) && (hl == rl || host[hl - rl - 1] == '.')) return TRUE;
    }
    return FALSE;
}
static void ab_add_host(GPtrArray *hosts, GHashTable *seen, const char *raw) {
    if (!raw || !*raw) return;
    char *h = g_ascii_strdown(raw, -1);
    if (ab_host_ok(h) && !g_hash_table_contains(seen, h)) { g_hash_table_add(seen, g_strdup(h)); g_ptr_array_add(hosts, h); }
    else g_free(h);
}
static void ab_write_hosts(void) {
    /* only inside WRLD OS: never touch a real Linux computer's hosts file */
    if (access("/dev/wrld/window", F_OK) != 0 && access("/mnt/c/WRLD", F_OK) != 0) return;
    GPtrArray *allows = g_ptr_array_new_with_free_func(g_free);
    GPtrArray *hosts = g_ptr_array_new_with_free_func(g_free);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    char *text = NULL;
    if (g_file_get_contents(ADBLOCK_USER, &text, NULL, NULL)) {
        char **lines = g_strsplit_set(text, "\r\n", -1);
        for (char **l = lines; *l; l++) {
            char *t = g_strstrip(*l);
            if (!*t || *t == ';' || *t == '!' || *t == '#') continue;
            if (t[0] == '@' && t[1] == '@' && t[2]) {
                char *d = g_ascii_strdown(g_strstrip(t + 2), -1);
                if (ab_host_ok(d)) g_ptr_array_add(allows, d); else g_free(d);
                continue;
            }
            if (t[0] == '|' && t[1] == '|') t += 2;
            size_t n = strlen(t);
            while (n && (t[n - 1] == '^' || g_ascii_isspace(t[n - 1]))) t[--n] = 0;
            if (!*t || strchr(t, '/')) continue;
            ab_add_host(hosts, seen, t);
        }
        g_strfreev(lines); g_free(text); text = NULL;
    }
    if (ab_on && g_file_get_contents(ADBLOCK_HOSTS_LIST, &text, NULL, NULL)) {
        char **lines = g_strsplit_set(text, "\r\n", -1);
        for (char **l = lines; *l; l++) {
            char *t = g_strstrip(*l);
            if (!*t || *t == '#' || *t == ';' || *t == '!') continue;
            char *sp = t;
            while (*sp && !g_ascii_isspace(*sp)) sp++;
            *sp = 0;
            ab_add_host(hosts, seen, t);
        }
        g_strfreev(lines); g_free(text);
    }
    GString *out = g_string_new("# Generated by THE WRLD OS ad blocker. Do not edit.\n"
                               "127.0.0.1 localhost\n::1 localhost\n");
    if (ab_on) {
        for (guint i = 0; i < hosts->len; i++) {
            const char *h = g_ptr_array_index(hosts, i);
            if (!ab_host_allowed(h, allows)) g_string_append_printf(out, "0.0.0.0 %s\n", h);
        }
    } else g_string_append(out, "# Ad blocker off.\n");
    FILE *f = fopen(ADBLOCK_HOSTS_FILE, "w");
    if (f) {
        if (fwrite(out->str, 1, out->len, f) != out->len) { /* best effort: WRLD OS also writes the file */ }
        fclose(f);
    }
    g_string_free(out, TRUE);
    g_hash_table_destroy(seen);
    g_ptr_array_free(hosts, TRUE);
    g_ptr_array_free(allows, TRUE);
}

#ifndef WRLDWEB_WPE
static void ab_saved(GObject *src, GAsyncResult *res, gpointer d) {
    (void)d; GError *e = NULL;
    WebKitUserContentFilter *f = webkit_user_content_filter_store_save_finish(WEBKIT_USER_CONTENT_FILTER_STORE(src), res, &e);
    if (!f) { g_printerr("wrldweb: the ad blocker's rules did not compile: %s\n", e ? e->message : "?"); g_clear_error(&e); return; }
    if (ab_filter) webkit_user_content_filter_unref(ab_filter);
    ab_filter = f;
    ab_applied = FALSE;
    if (ab_on) {
        webkit_user_content_manager_remove_all_filters(ucm);
        webkit_user_content_manager_add_filter(ucm, ab_filter);
        ab_applied = TRUE;
    }
}
/* the user's own list: servers to block, elements to hide, sites to leave alone */
static void ab_user_rules(GString *j) {
    char *text = NULL;
    if (!g_file_get_contents(ADBLOCK_USER, &text, NULL, NULL)) return;
    char **lines = g_strsplit_set(text, "\r\n", -1);
    GString *allow = g_string_new(NULL), *hide = g_string_new(NULL);
    for (char **l = lines; *l; l++) {
        char *t = g_strstrip(*l);
        if (!*t || *t == ';' || *t == '!') continue;
        if (t[0] == '#' && t[1] == '#' && (t[2] == '.' || t[2] == '#') && t[3]) {
            if (hide->len) g_string_append(hide, ", ");
            g_string_append(hide, t + 2);
            continue;
        }
        if (*t == '#') continue;
        if (t[0] == '@' && t[1] == '@' && t[2]) {
            if (allow->len) g_string_append_c(allow, ',');
            char *dom = g_strconcat("*", g_ascii_strdown(t + 2, -1), NULL);
            json_str(allow, dom); g_free(dom);
            continue;
        }
        if (t[0] == '|' && t[1] == '|') t += 2;
        size_t n = strlen(t); if (n && t[n - 1] == '^') t[n - 1] = 0;
        if (!*t || strchr(t, '/')) continue;
        char *esc = g_regex_escape_string(g_ascii_strdown(t, -1), -1);
        char *re = g_strconcat("^[a-z]+://([^/:]*\\.)?", esc, "[/:]", NULL);
        g_string_append(j, ",{\"trigger\":{\"url-filter\":"); json_str(j, re); g_string_append(j, "},\"action\":{\"type\":\"block\"}}");
        g_free(re); g_free(esc);
    }
    if (hide->len) { g_string_append(j, ",{\"trigger\":{\"url-filter\":\".*\"},\"action\":{\"type\":\"css-display-none\",\"selector\":"); json_str(j, hide->str); g_string_append(j, "}}"); }
    if (allow->len) g_string_append_printf(j, ",{\"trigger\":{\"url-filter\":\".*\",\"if-top-url\":[%s]},\"action\":{\"type\":\"ignore-previous-rules\"}}", allow->str);
    g_string_free(allow, TRUE); g_string_free(hide, TRUE);
    g_strfreev(lines); g_free(text);
}
#endif

/* the rules again (at start, and when Internet Options change, which also covers an edited list) */
static void ab_load(void) {
    ab_write_hosts();
#ifndef WRLDWEB_WPE
    char *base = NULL; gsize n = 0;
    if (!g_file_get_contents(ADBLOCK_RULES, &base, &n, NULL) || n < 2) { g_free(base); base = g_strdup("[]"); n = 2; }
    GString *j = g_string_new_len(base, (gssize)n);
    while (j->len && j->str[j->len - 1] != ']') g_string_truncate(j, j->len - 1);
    if (j->len) g_string_truncate(j, j->len - 1);
    gsize mark = j->len;
    ab_user_rules(j);
    if (mark == 1 && j->len > 1 && j->str[1] == ',') g_string_erase(j, 1, 1);   /* no built-in rules: no leading comma */
    g_string_append_c(j, ']');
    gsize len = j->len;
    GBytes *b2 = g_bytes_new_take(g_string_free(j, FALSE), len);
    g_free(base);
    if (!ab_store) ab_store = webkit_user_content_filter_store_new("/tmp/wrldweb-filters");
    webkit_user_content_filter_store_save(ab_store, "wrld-adblock", b2, NULL, ab_saved, NULL);
    g_bytes_unref(b2);
#else
    /* WPE 2.54.2 can assert in its content-rule serializer during startup.
     * The injected hider script and the /etc/hosts list above do the work here. */
#endif
}
static void ab_init(void) {
    ucm = webkit_user_content_manager_new();
    static const char *const yt[] = { "https://*.youtube.com/*", "https://youtube.com/*", "https://*.youtube-nocookie.com/*", NULL };
    ab_script = webkit_user_script_new(ab_youtube_js, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, yt, NULL);
    char *hjs = ab_build_hide_js();
    ab_hide_script = webkit_user_script_new(hjs, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    g_free(hjs);
    if (ab_on) {
        webkit_user_content_manager_add_script(ucm, ab_script);
        if (ab_hide_script) webkit_user_content_manager_add_script(ucm, ab_hide_script);
    }
    ab_load();
}
static void ab_set(gboolean on) {
    if (on == ab_on) return;
    ab_on = on;
    if (!ucm) { ab_write_hosts(); return; }
    if (on) {
        if (ab_script) webkit_user_content_manager_add_script(ucm, ab_script);
        if (ab_hide_script) webkit_user_content_manager_add_script(ucm, ab_hide_script);
        ab_load();
    } else {
#ifndef WRLDWEB_WPE
        webkit_user_content_manager_remove_all_filters(ucm);
        ab_applied = FALSE;
#endif
        if (ab_script) webkit_user_content_manager_remove_script(ucm, ab_script);
        if (ab_hide_script) webkit_user_content_manager_remove_script(ucm, ab_hide_script);
        ab_write_hosts();
    }
}
/* zero tolerance mode (the default): stricter selectors and host/URL heuristics in the hider */
static void ab_set_zero(gboolean zero) {
    if (zero == ab_zero) return;
    ab_zero = zero;
    if (!ucm) return;
    if (ab_hide_script) {
        if (ab_on) webkit_user_content_manager_remove_script(ucm, ab_hide_script);
        webkit_user_script_unref(ab_hide_script);
        ab_hide_script = NULL;
    }
    char *hjs = ab_build_hide_js();
    ab_hide_script = webkit_user_script_new(hjs, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    g_free(hjs);
    if (ab_on && ab_hide_script) webkit_user_content_manager_add_script(ucm, ab_hide_script);
}
