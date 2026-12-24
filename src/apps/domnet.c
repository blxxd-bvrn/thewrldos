/* The WRLD Browser's DOM: the parts that stay C. The document tree interface (jsapi.h
 * dom_*) is rust/src/dom.rs; fetching talks to the HTTP client, and the wall clock is
 * returned as a double, which the 64-bit kernel's soft-float Rust code cannot hand to C. */
#include "kernel.h"
#include "fs.h"
#include "net.h"
#include "wm.h"
#include "browser.h"
#include "jsapi.h"

#define PG ((page_t *)page)

/* The layout of ctrl_t and page_t for the Rust copies in rust/src/dom.rs, which rust_init
 * checks at boot. */
const uint32_t rust_dom_layout[12] = {
    sizeof(ctrl_t), offsetof(ctrl_t, node), offsetof(ctrl_t, checked), offsetof(ctrl_t, optvals),
    offsetof(page_t, title), offsetof(page_t, referrer), offsetof(page_t, ctrls), offsetof(page_t, nctrls),
    offsetof(page_t, blocked), offsetof(page_t, tree_dirty), offsetof(page_t, title_dirty), offsetof(page_t, scripts_pending),
};

/* ---------------- network ---------------- */
static bool page_is_local(const char *pu) {
    return !pu || !*pu || !strncasecmp(pu, "file:", 5) || !strncasecmp(pu, "wrld:", 5) ||
           !strncasecmp(pu, "about:", 6) || !strncasecmp(pu, "data:", 5);
}
/* "scheme://host[:port]" with default ports omitted, lower-cased by url_parse. */
static bool url_origin(const char *u, char *out, int cap) {
    char sch[8], host[256], path[8]; uint16_t port;
    if (!u || !*u) return false;
    if (!url_parse(u, sch, host, sizeof host, &port, path, sizeof path)) return false;
    if (strcmp(sch, "http") && strcmp(sch, "https")) return false;
    if (!host[0]) return false;
    if (!strcmp(sch, "http") && port == 80) snprintf(out, cap, "http://%s", host);
    else if (!strcmp(sch, "https") && port == 443) snprintf(out, cap, "https://%s", host);
    else snprintf(out, cap, "%s://%s:%u", sch, host, (unsigned)port);
    return true;
}
static bool cors_allows(const char *allow_origin, const char *page_origin) {
    if (!allow_origin || !*allow_origin) return false;
    if (!strcmp(allow_origin, "*")) return true;
    return !strcasecmp(allow_origin, page_origin);
}
int dom_fetch(void *page, const char *url, const char *method, const char *body, char **out, int *outlen, int *status, char **ctype) {
    *out = NULL; *ctype = NULL; *outlen = 0; *status = 0;
    if (!method || !*method) method = "GET";
    if (!strncasecmp(url, "file:", 5)) {
        /* Only local pages (file:, wrld:, about:, data:, or the home page) may read local files. */
        if (!page_is_local(PG->url)) return 0;
        const char *pth = url + 5; while (*pth == '/') pth++;
        const char *end = pth; while (*end && *end != '?' && *end != '#') end++;
        char vp[600]; int o = 0;
        for (const char *q = pth; q < end && o < (int)sizeof vp - 1; q++) {
            unsigned char c;
            if (*q == '%' && q + 2 < end && isxdigit((unsigned char)q[1]) && isxdigit((unsigned char)q[2])) {
                char h[3] = { q[1], q[2], 0 }; c = (unsigned char)strtoul(h, NULL, 16); q += 2;
            } else c = (unsigned char)*q;
            vp[o++] = c == '/' ? '\\' : (char)c;
        }
        vp[o] = 0;
        uint32_t l; uint8_t *d = vfs_read_file(vp, &l);
        if (!d) return 0;
        *out = kmalloc(l + 1); if (!*out) { kfree(d); return 0; }
        memcpy(*out, d, l); (*out)[l] = 0; *outlen = l; kfree(d);
        *status = 200; *ctype = strdup("text/plain");
        return 1;
    }
    if (adblock_blocks(url, PG->url)) { PG->blocked++; return 0; }
    char page_origin[320], target_origin[320];
    if (!url_origin(PG->url, page_origin, sizeof page_origin)) strlcpy(page_origin, "null", sizeof page_origin);
    bool target_http = url_origin(url, target_origin, sizeof target_origin);
    bool cross = target_http && strcasecmp(page_origin, target_origin) != 0;
    bool is_options = !strcasecmp(method, "OPTIONS");
    http_response_t r;
    bool ok = body || strcasecmp(method, "GET") ? http_request(method, url, "application/x-www-form-urlencoded", body ? body : "", body ? strlen(body) : 0, &r, NULL, NULL)
                                                : http_get(url, &r, NULL, NULL);
    if (!ok) { http_free(&r); return 0; }
    /* fetch/XHR CORS: a cross-origin HTTP(S) response is usable only when the server
     * allows this page's origin (or "*"). Same-origin responses are unaffected. */
    if (cross && !cors_allows(r.allow_origin, page_origin)) {
        http_free(&r); *status = 0; return 0;
    }
    /* A cross-origin preflight response reports its allowed methods to the script. */
    if (cross && is_options && r.allow_methods[0]) {
        uint32_t l = (uint32_t)strlen(r.allow_methods);
        char *m = kmalloc(l + 1);
        if (!m) { http_free(&r); return 0; }
        memcpy(m, r.allow_methods, l + 1);
        *out = m; *outlen = (int)l;
        *status = r.status; *ctype = strdup(r.content_type);
        http_free(&r);
        return 1;
    }
    /* the engine wants UTF-8 text; pass the bytes through unchanged */
    *out = kmalloc(r.body_len + 1);
    if (!*out) { http_free(&r); return 0; }
    memcpy(*out, r.body, r.body_len); (*out)[r.body_len] = 0; *outlen = r.body_len;
    *status = r.status; *ctype = strdup(r.content_type);
    http_free(&r);
    return 1;
}
double dom_epoch_ms(void) {
    rtc_time_t t; rtc_read(&t);
    int y = t.year, m = t.month, d = t.day;
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400), doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    return (double)((days * 86400 + t.hour * 3600 + t.minute * 60 + t.second) * 1000);
}
