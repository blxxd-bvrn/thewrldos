/* .WRLDLOGON file format parser, serializer, defaults, and catalog.
 *
 * This codebase owns the .wrldlogon INI format stored in LOGON_SKIN_DIR.
 * Welcome-screen rendering lives in src/gui/logon_theme.c, interactive sign-in
 * lives in src/gui/logon.c, and desktop .wrldstyle files live in src/wrldstyle/. */
#include "kernel.h"
#include "wrldlogon.h"
#include "disk.h"
#include "fs.h"

/* ---------------- colour roles ---------------- */
static const struct { const char *key, *signin, *classic; } roles[LC_COUNT] = {
    [LC_BG_TOP]        = { "bg_top", "Background (top)", "Top and bottom bars (dark)" },
    [LC_BG_BOTTOM]     = { "bg_bottom", "Background (bottom)", "Top and bottom bars (light)" },
    [LC_GLOW1]         = { "glow1", "Glow (left and bottom)", "Centre glow" },
    [LC_GLOW2]         = { "glow2", "Glow (centre)", "Edge colour" },
    [LC_GLOW3]         = { "glow3", "Glow (right) and top tab", "Top line" },
    [LC_ACCENT]        = { "accent", "Power icon", "Bottom line" },
    [LC_TEXT]          = { "text", "Text", "Text" },
    [LC_SUBTEXT]       = { "subtext", "Title and dim text", "Hints" },
    [LC_PANEL_TOP]     = { "panel_top", "Panel (top)", "Highlight (left)" },
    [LC_PANEL_BOTTOM]  = { "panel_bottom", "Panel (bottom)", "Highlight (right)" },
    [LC_PANEL_TEXT]    = { "panel_text", "Panel text", NULL },
    [LC_BUTTON_TOP]    = { "button_top", "Button (top)", "Picture frame (pointed at)" },
    [LC_BUTTON_BOTTOM] = { "button_bottom", "Button (bottom)", "Picture frame" },
    [LC_BUTTON_TEXT]   = { "button_text", "Button text", NULL },
};

const char *logon_color_key(int r) { return r >= 0 && r < LC_COUNT ? roles[r].key : ""; }
const char *logon_color_label(int r, int layout) {
    if (r < 0 || r >= LC_COUNT) return NULL;
    return layout == LOGON_LAYOUT_CLASSIC ? roles[r].classic : roles[r].signin;
}
const char *logon_layout_name(int l) { return l == LOGON_LAYOUT_CLASSIC ? "Classic (XP)" : "Sign-in screen"; }

void logon_skin_defaults(logon_skin_t *s, int layout) {
    memset(s, 0, sizeof *s);
    s->layout = layout == LOGON_LAYOUT_CLASSIC ? LOGON_LAYOUT_CLASSIC : LOGON_LAYOUT_SIGNIN;
    s->show_clock = s->show_guest = s->show_help = s->show_globe = true;
    uint32_t *c = s->col;
    if (s->layout == LOGON_LAYOUT_CLASSIC) {
        strlcpy(s->name, "Classic", sizeof s->name);
        strlcpy(s->title, "welcome", sizeof s->title);
        strlcpy(s->subtitle, "To begin, click your user name", sizeof s->subtitle);
        c[LC_BG_TOP] = HEX(0x00309C); c[LC_BG_BOTTOM] = HEX(0x003CB4);
        c[LC_GLOW1] = HEX(0x7AA0F0); c[LC_GLOW2] = HEX(0x5A7EDC); c[LC_GLOW3] = HEX(0xB8D0FF);
        c[LC_ACCENT] = HEX(0xE88A30); c[LC_TEXT] = WHITE; c[LC_SUBTEXT] = HEX(0xD8E4F8);
        c[LC_PANEL_TOP] = HEX(0x00309C); c[LC_PANEL_BOTTOM] = HEX(0x5A7EDC); c[LC_PANEL_TEXT] = WHITE;
        c[LC_BUTTON_TOP] = HEX(0xFFC830); c[LC_BUTTON_BOTTOM] = WHITE; c[LC_BUTTON_TEXT] = HEX(0x0A2A8C);
    } else {
        strlcpy(s->name, "Sign In", sizeof s->name);
        strlcpy(s->title, "welcome to", sizeof s->title);
        strlcpy(s->subtitle, "Click on your name to sign in", sizeof s->subtitle);
        strlcpy(s->brand, OS_NAME, sizeof s->brand);
        c[LC_BG_TOP] = HEX(0x0A1CA6); c[LC_BG_BOTTOM] = HEX(0x1A36C4);
        c[LC_GLOW1] = HEX(0x3A62F2); c[LC_GLOW2] = HEX(0x8A72C4); c[LC_GLOW3] = HEX(0x7C9ACC);
        c[LC_ACCENT] = HEX(0xD8442A); c[LC_TEXT] = WHITE; c[LC_SUBTEXT] = HEX(0xC4D2FF);
        c[LC_PANEL_TOP] = HEX(0xDCEBFF); c[LC_PANEL_BOTTOM] = HEX(0x86ACF0); c[LC_PANEL_TEXT] = HEX(0x08123C);
        c[LC_BUTTON_TOP] = WHITE; c[LC_BUTTON_BOTTOM] = HEX(0xC4D6F6); c[LC_BUTTON_TEXT] = HEX(0x0A2A8C);
    }
    strlcpy(s->file, s->name, sizeof s->file);
}

/* ---------------- skin files ---------------- */
#define MAX_SKINS 32
static logon_skin_t skins[MAX_SKINS];
static int nskins;
static bool skins_loaded;
static const char *const builtin_skins[] = { "Sign In", "XP Classic", "Midnight", "Sunrise", "Olive Classic" };

static uint32_t parse_col(const char *v) {
    while (*v == ' ') v++;
    if (*v == '#') v++;
    return 0xFF000000u | (strtoul(v, NULL, 16) & 0xFFFFFF);
}
static bool parse_bool(const char *v) { return *v == '1' || *v == 'y' || *v == 'Y' || *v == 't' || *v == 'T'; }

static bool ini_find(const char *txt, const char *key, char *out, int cap) {
    int kl = strlen(key);
    for (const char *line = txt; *line;) {
        const char *e = line; while (*e && *e != '\n') e++;
        const char *p = line; while (*p == ' ' || *p == '\t') p++;
        if (!strncasecmp(p, key, kl)) {
            const char *q = p + kl; while (*q == ' ' || *q == '\t') q++;
            if (*q == '=') {
                q++; while (*q == ' ' || *q == '\t') q++;
                int n = 0; while (q < e && *q != '\r' && n < cap - 1) out[n++] = *q++;
                while (n && (out[n - 1] == ' ' || out[n - 1] == '\t')) n--;
                out[n] = 0;
                return true;
            }
        }
        line = *e ? e + 1 : e;
    }
    return false;
}

static bool parse_skin(const char *file, logon_skin_t *s) {
    char path[200]; snprintf(path, sizeof path, LOGON_SKIN_DIR "\\%s." LOGON_SKIN_EXT, file);
    uint32_t len;
    char *raw = (char *)vfs_read_file(path, &len);
    if (!raw) return false;
    char *txt = kmalloc(len + 1);
    if (!txt) { kfree(raw); return false; }
    memcpy(txt, raw, len); txt[len] = 0; kfree(raw);
    char v[200];
    int layout = ini_find(txt, "Layout", v, sizeof v) && !strcasecmp(v, "classic") ? LOGON_LAYOUT_CLASSIC : LOGON_LAYOUT_SIGNIN;
    logon_skin_defaults(s, layout);
    strlcpy(s->file, file, sizeof s->file);
    strlcpy(s->name, file, sizeof s->name);
    if (ini_find(txt, "Name", v, sizeof v) && *v) strlcpy(s->name, v, sizeof s->name);
    if (ini_find(txt, "Description", v, sizeof v)) strlcpy(s->desc, v, sizeof s->desc);
    if (ini_find(txt, "Title", v, sizeof v)) strlcpy(s->title, v, sizeof s->title);
    if (ini_find(txt, "Subtitle", v, sizeof v)) strlcpy(s->subtitle, v, sizeof s->subtitle);
    if (ini_find(txt, "Brand", v, sizeof v)) strlcpy(s->brand, v, sizeof s->brand);
    if (ini_find(txt, "Image", v, sizeof v)) strlcpy(s->image, v, sizeof s->image);
    if (ini_find(txt, "ShowClock", v, sizeof v)) s->show_clock = parse_bool(v);
    if (ini_find(txt, "ShowGuest", v, sizeof v)) s->show_guest = parse_bool(v);
    if (ini_find(txt, "ShowHelp", v, sizeof v)) s->show_help = parse_bool(v);
    if (ini_find(txt, "ShowGlobe", v, sizeof v)) s->show_globe = parse_bool(v);
    for (int i = 0; i < LC_COUNT; i++) if (ini_find(txt, roles[i].key, v, sizeof v) && *v) s->col[i] = parse_col(v);
    kfree(txt);
    return true;
}

static void add_skin(const char *file, bool builtin) {
    if (nskins >= MAX_SKINS) return;
    for (int i = 0; i < nskins; i++) if (!strcasecmp(skins[i].file, file)) return;
    logon_skin_t *s = &skins[nskins];
    if (!parse_skin(file, s)) {
        if (!builtin) return;
        logon_skin_defaults(s, !strcasecmp(file, "XP Classic") ? LOGON_LAYOUT_CLASSIC : LOGON_LAYOUT_SIGNIN);
        if (strcasecmp(file, "Sign In") && strcasecmp(file, "XP Classic")) return;
        strlcpy(s->file, file, sizeof s->file); strlcpy(s->name, file, sizeof s->name);
    }
    s->builtin = builtin;
    nskins++;
}

void logon_skins_load(void) {
    nskins = 0;
    skins_loaded = true;
    for (unsigned i = 0; i < ARRAY_LEN(builtin_skins); i++) add_skin(builtin_skins[i], true);
    vnode_t *d = vfs_resolve(LOGON_SKIN_DIR, NULL);
    if (d) {
        vfs_sort_children(d);
        for (vnode_t *n = d->child; n; n = n->next) {
            if (n->dir || strcasecmp(vfs_ext(n->name), LOGON_SKIN_EXT)) continue;
            char f[64]; strlcpy(f, n->name, sizeof f);
            char *dot = strrchr(f, '.'); if (dot) *dot = 0;
            add_skin(f, false);
        }
    }
}

int logon_skin_count(void) { if (!skins_loaded) logon_skins_load(); return nskins; }
const logon_skin_t *logon_skin_get(int i) { if (!skins_loaded) logon_skins_load(); return &skins[CLAMP(i, 0, nskins - 1)]; }
int logon_skin_find(const char *name) {
    if (!name || !*name) return -1;
    int n = logon_skin_count();
    for (int i = 0; i < n; i++) if (!strcasecmp(skins[i].file, name) || !strcasecmp(skins[i].name, name)) return i;
    return -1;
}
int logon_skin_current_index(void) {
    int i = logon_skin_find(settings_get("logon_skin"));
    if (i < 0) i = logon_skin_find(LOGON_DEFAULT_SKIN);
    return i < 0 ? 0 : i;
}
const logon_skin_t *logon_skin_current(void) { return logon_skin_get(logon_skin_current_index()); }
void logon_skin_set_current(const char *file) { settings_set("logon_skin", file); settings_save(); }

static void sanitize_file(const char *name, char *out, int cap) {
    int n = 0;
    for (const char *p = name; *p && n < cap - 1; p++) {
        char ch = *p;
        if (strchr("\\/:*?\"<>|", ch) || (uint8_t)ch < 32) ch = '_';
        out[n++] = ch;
    }
    while (n && (out[n - 1] == ' ' || out[n - 1] == '.')) n--;
    out[n] = 0;
    if (!n) strlcpy(out, "My Skin", cap);
}

bool logon_skin_save(const logon_skin_t *s) {
    char file[64]; sanitize_file(s->file[0] ? s->file : s->name, file, sizeof file);
    char *t = kmalloc(4096);
    if (!t) return false;
    int o = snprintf(t, 4096,
        "; THE WRLD OS logon skin, made with Logon Skin Maker. You can also edit it here.\r\n"
        "; Layout is signin or classic. Colours are #RRGGBB. Image is a PNG, JPEG, GIF or BMP\r\n"
        "; path (leave it empty for the drawn background).\r\n\r\n"
        "[Skin]\r\nName=%s\r\nDescription=%s\r\nLayout=%s\r\n\r\n"
        "[Text]\r\nTitle=%s\r\nSubtitle=%s\r\nBrand=%s\r\n\r\n"
        "[Background]\r\nImage=%s\r\n\r\n"
        "[Options]\r\nShowClock=%d\r\nShowGuest=%d\r\nShowHelp=%d\r\nShowGlobe=%d\r\n\r\n[Colors]\r\n",
        s->name, s->desc, s->layout == LOGON_LAYOUT_CLASSIC ? "classic" : "signin",
        s->title, s->subtitle, s->brand, s->image,
        s->show_clock, s->show_guest, s->show_help, s->show_globe);
    for (int i = 0; i < LC_COUNT && o < 4000; i++) o += snprintf(t + o, 4096 - o, "%s=#%06X\r\n", roles[i].key, s->col[i] & 0xFFFFFF);
    vfs_mkdir_p(LOGON_SKIN_DIR);
    char path[200]; snprintf(path, sizeof path, LOGON_SKIN_DIR "\\%s." LOGON_SKIN_EXT, file);
    bool ok = vfs_write_file(path, t, strlen(t)) != NULL;
    kfree(t);
    if (ok) logon_skins_load();
    return ok;
}

bool logon_skin_delete(const char *file) {
    char path[200]; snprintf(path, sizeof path, LOGON_SKIN_DIR "\\%s." LOGON_SKIN_EXT, file);
    vnode_t *n = vfs_resolve(path, NULL);
    bool ok = n && vfs_delete(n);
    logon_skins_load();
    return ok;
}
