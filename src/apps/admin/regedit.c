/* Registry Editor (regedit): the registry Win32 programs see (C:\WRLD\registry.dat), through
 * the same advapi32 functions they call (rust/src/kernel/winreg.rs, found in registry_api).
 * A tree of keys on the left, the selected key's values on the right; new, modify, rename,
 * delete, find, and .reg files in and out (REGEDIT4, and Windows' version 5 files). */
#include "admin.h"

#ifdef __x86_64__
#define RAPI __attribute__((ms_abi))
#else
#define RAPI __attribute__((stdcall))
#endif
typedef uintptr_t HK;
typedef struct { const char *group, *name; void *fn; } regapi_t;
extern const regapi_t registry_api[];

static int32_t (RAPI *pOpen)(HK, const char *, uint32_t, uint32_t, HK *);
static int32_t (RAPI *pCreate)(HK, const char *, uint32_t, char *, uint32_t, uint32_t, void *, HK *, uint32_t *);
static int32_t (RAPI *pClose)(HK);
static int32_t (RAPI *pEnumKey)(HK, uint32_t, char *, uint32_t *, uint32_t *, char *, uint32_t *, void *);
static int32_t (RAPI *pEnumVal)(HK, uint32_t, char *, uint32_t *, uint32_t *, uint32_t *, uint8_t *, uint32_t *);
static int32_t (RAPI *pSet)(HK, const char *, uint32_t, uint32_t, const uint8_t *, uint32_t);
static int32_t (RAPI *pDelVal)(HK, const char *);
static int32_t (RAPI *pDelTree)(HK, const char *);
static int32_t (RAPI *pQuery)(HK, const char *, uint32_t *, uint32_t *, uint8_t *, uint32_t *);

static void *rfind(const char *name) {
    for (const regapi_t *e = registry_api; e->name; e++) if (!strcmp(e->group, "advapi32") && !strcmp(e->name, name)) return e->fn;
    return NULL;
}
static bool rk_bind(void) {
    if (pOpen) return true;
    pOpen = (typeof(pOpen))rfind("RegOpenKeyExA");
    pCreate = (typeof(pCreate))rfind("RegCreateKeyExA");
    pClose = (typeof(pClose))rfind("RegCloseKey");
    pEnumKey = (typeof(pEnumKey))rfind("RegEnumKeyExA");
    pEnumVal = (typeof(pEnumVal))rfind("RegEnumValueA");
    pSet = (typeof(pSet))rfind("RegSetValueExA");
    pDelVal = (typeof(pDelVal))rfind("RegDeleteValueA");
    pDelTree = (typeof(pDelTree))rfind("RegDeleteTreeA");
    pQuery = (typeof(pQuery))rfind("RegQueryValueExA");
    return pOpen && pCreate && pClose && pEnumKey && pEnumVal && pSet && pDelVal && pDelTree && pQuery;
}

enum { E_MORE = 234, E_NOMORE = 259 };
enum { T_NONE = 0, T_SZ = 1, T_EXPAND = 2, T_BINARY = 3, T_DWORD = 4, T_MULTI = 7, T_QWORD = 11 };
#define PATHL 320
#define MAXN 1500
#define MAXEXP 400
#define MAXV 600
#define MAXKIDS 768
#define DATAMAX 16384

static const struct { const char *name, *abbr; HK h; } roots[] = {
    { "HKEY_CLASSES_ROOT", "HKCR", 0x80000000u }, { "HKEY_CURRENT_USER", "HKCU", 0x80000001u },
    { "HKEY_LOCAL_MACHINE", "HKLM", 0x80000002u }, { "HKEY_USERS", "HKU", 0x80000003u },
    { "HKEY_CURRENT_CONFIG", "HKCC", 0x80000005u },
};

/* "HKEY_LOCAL_MACHINE\SOFTWARE" -> the root's handle, and *sub "SOFTWARE" */
static HK rk_root(const char *path, const char **sub) {
    const char *bs = strchr(path, '\\');
    int l = bs ? (int)(bs - path) : (int)strlen(path);
    for (unsigned i = 0; i < ARRAY_LEN(roots); i++)
        if (((int)strlen(roots[i].name) == l && !strncasecmp(path, roots[i].name, l)) || ((int)strlen(roots[i].abbr) == l && !strncasecmp(path, roots[i].abbr, l))) {
            *sub = bs ? bs + 1 : path + l;
            return roots[i].h;
        }
    return 0;
}
static bool rk_open(const char *path, bool create, HK *out) {
    const char *sub;
    HK root = rk_root(path, &sub);
    if (!root) return false;
    if (!*sub) { *out = root; return true; }
    HK h = 0;
    int32_t e = create ? pCreate(root, sub, 0, NULL, 0, 0xF003F, NULL, &h, NULL) : pOpen(root, sub, 0, 0x20019, &h);
    if (e || !h) return false;
    *out = h;
    return true;
}
static void rk_close(HK h) { if (h && h < (HK)0x80000000u) pClose(h); }
static int name_cmp(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }
static void sort_names(char (*n)[128], int k) {
    for (int i = 1; i < k; i++) for (int j = i; j > 0 && name_cmp(n[j - 1], n[j]) > 0; j--) { char t[128]; memcpy(t, n[j], 128); memcpy(n[j], n[j - 1], 128); memcpy(n[j - 1], t, 128); }
}
static int rk_subkeys(HK h, char (*names)[128], int max) {
    int n = 0;
    for (uint32_t i = 0; n < max && i < 100000; i++) {
        char nm[256]; uint32_t cc = sizeof nm;
        int32_t e = pEnumKey(h, i, nm, &cc, NULL, NULL, NULL, NULL);
        if (e == E_NOMORE) break;
        if (e) { if (e == E_MORE) continue; break; }
        strlcpy(names[n++], nm, 128);
    }
    sort_names(names, n);
    return n;
}
static bool rk_has_kids(HK h) { char nm[256]; uint32_t cc = sizeof nm; return pEnumKey(h, 0, nm, &cc, NULL, NULL, NULL, NULL) == 0; }
static bool rk_child_has_kids(HK parent, const char *name) {
    HK c = 0;
    if (pOpen(parent, name, 0, 0x20019, &c) || !c) return false;
    bool k = rk_has_kids(c);
    rk_close(c);
    return k;
}
static const char *type_name(uint32_t t) {
    switch (t) {
    case T_NONE: return "REG_NONE"; case T_SZ: return "REG_SZ"; case T_EXPAND: return "REG_EXPAND_SZ"; case T_BINARY: return "REG_BINARY";
    case T_DWORD: return "REG_DWORD"; case 5: return "REG_DWORD_BIG_ENDIAN"; case 6: return "REG_LINK"; case T_MULTI: return "REG_MULTI_SZ";
    case 8: return "REG_RESOURCE_LIST"; case T_QWORD: return "REG_QWORD"; default: return "REG_UNKNOWN";
    }
}
static void fmt_data(uint32_t t, const uint8_t *d, uint32_t n, char *out, int cap) {
    out[0] = 0;
    if (t == T_SZ || t == T_EXPAND) {
        int k = 0;
        for (uint32_t i = 0; i < n && d[i] && k < cap - 1; i++) out[k++] = d[i] < 32 ? ' ' : d[i];
        out[k] = 0;
    } else if (t == T_MULTI) {
        int k = 0;
        for (uint32_t i = 0; i < n && k < cap - 1; i++) {
            if (!d[i]) { if (i + 1 < n && d[i + 1]) out[k++] = ' '; continue; }
            out[k++] = d[i] < 32 ? ' ' : d[i];
        }
        out[k] = 0;
    } else if (t == T_DWORD && n >= 4) {
        uint32_t v = d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24;
        snprintf(out, cap, "0x%08x (%u)", v, v);
    } else if (t == T_QWORD && n >= 8) {
        uint32_t lo = d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24, hi = d[4] | d[5] << 8 | d[6] << 16 | (uint32_t)d[7] << 24;
        unsigned long long v = ((unsigned long long)hi << 32) | lo;
        snprintf(out, cap, "0x%08x%08x (%llu)", hi, lo, v);
    } else if (!n) strlcpy(out, "(zero-length binary value)", cap);
    else {
        int k = 0;
        for (uint32_t i = 0; i < n && k < cap - 4; i++) k += snprintf(out + k, cap - k, "%02x ", d[i]);
        if (k) out[k - 1] = 0;
    }
}

/* ---------------- state ---------------- */
typedef struct { char name[128]; uint32_t type, size; bool notset; char shown[200]; } rval_t;
typedef struct {
    adm_node_t *nodes; char (*paths)[PATHL]; int nn, tsel, tscroll;
    char (*exp)[PATHL]; int nexp;
    rval_t *vals; int nv, vsel, vscroll;
    char cur[PATHL];
    int pane;                     /* 0 tree, 1 values */
    char find[128]; int find_n;
    window_t *win;
} rg_t;
static window_t *rg_win;

static bool is_exp(rg_t *g, const char *p) { for (int i = 0; i < g->nexp; i++) if (!strcasecmp(g->exp[i], p)) return true; return false; }
static void set_exp(rg_t *g, const char *p, bool on) {
    for (int i = 0; i < g->nexp; i++) if (!strcasecmp(g->exp[i], p)) { if (!on) { memmove(g->exp[i], g->exp[i + 1], (g->nexp - i - 1) * PATHL); g->nexp--; } return; }
    if (on && g->nexp < MAXEXP) strlcpy(g->exp[g->nexp++], p, PATHL);
}
static int add_node(rg_t *g, const char *path, const char *label, int depth, int icon, bool kids) {
    if (g->nn >= MAXN) return -1;
    int i = g->nn++;
    adm_node_t *n = &g->nodes[i];
    strlcpy(n->label, label, sizeof n->label);
    n->depth = depth; n->icon = icon; n->kids = kids; n->open = kids && (depth == 0 || is_exp(g, path)); n->tag = i;
    strlcpy(g->paths[i], path, PATHL);
    return i;
}
static void expand_into(rg_t *g, const char *path, int depth) {
    HK h;
    if (depth > 30 || !rk_open(path, false, &h)) return;
    char (*names)[128] = kmalloc(MAXKIDS * 128);
    if (!names) { rk_close(h); return; }
    int n = rk_subkeys(h, names, MAXKIDS);
    for (int i = 0; i < n && g->nn < MAXN; i++) {
        char cp[PATHL]; snprintf(cp, sizeof cp, "%s\\%s", path, names[i]);
        bool kids = rk_child_has_kids(h, names[i]);
        int k = add_node(g, cp, names[i], depth, ICON_FOLDER, kids);
        if (k >= 0 && g->nodes[k].open) expand_into(g, cp, depth + 1);
    }
    kfree(names);
    rk_close(h);
}
static void rg_load_values(rg_t *g);
static void rg_rebuild(rg_t *g) {
    g->nn = 0;
    add_node(g, "", "Computer", 0, ICON_COMPUTER, true);
    for (unsigned r = 0; r < ARRAY_LEN(roots); r++) {
        HK h = roots[r].h;
        int k = add_node(g, roots[r].name, roots[r].name, 1, ICON_FOLDER, rk_has_kids(h));
        if (k >= 0 && g->nodes[k].open) expand_into(g, roots[r].name, 2);
    }
    g->tsel = 0;
    for (int i = 0; i < g->nn; i++) if (!strcasecmp(g->paths[i], g->cur)) { g->tsel = i; break; }
    if (g->tsel == 0) g->cur[0] = 0;
    rg_load_values(g);
}
static int val_cmp(const rval_t *a, const rval_t *b) { if (!a->name[0]) return -1; if (!b->name[0]) return 1; return strcasecmp(a->name, b->name); }
static void rg_load_values(rg_t *g) {
    g->nv = 0;
    HK h;
    if (!g->cur[0] || !rk_open(g->cur, false, &h)) return;
    uint8_t *buf = kmalloc(DATAMAX);
    if (!buf) { rk_close(h); return; }
    bool has_def = false;
    for (uint32_t i = 0; g->nv < MAXV && i < 100000; i++) {
        char nm[256]; uint32_t cc = sizeof nm, type = 0, sz = DATAMAX;
        int32_t e = pEnumVal(h, i, nm, &cc, NULL, &type, buf, &sz);
        if (e == E_NOMORE || (e && e != E_MORE)) break;
        rval_t *v = &g->vals[g->nv++];
        strlcpy(v->name, nm, sizeof v->name); v->type = type; v->size = sz; v->notset = false;
        if (e == E_MORE) strlcpy(v->shown, "(too large to show)", sizeof v->shown);
        else fmt_data(type, buf, sz, v->shown, sizeof v->shown);
        if (!nm[0]) has_def = true;
    }
    kfree(buf);
    rk_close(h);
    if (!has_def && g->nv < MAXV) {
        rval_t *v = &g->vals[g->nv++];
        memset(v, 0, sizeof *v); v->type = T_SZ; v->notset = true; strlcpy(v->shown, "(value not set)", sizeof v->shown);
    }
    for (int i = 1; i < g->nv; i++) for (int j = i; j > 0 && val_cmp(&g->vals[j - 1], &g->vals[j]) > 0; j--) { rval_t t = g->vals[j]; g->vals[j] = g->vals[j - 1]; g->vals[j - 1] = t; }
    if (g->vsel >= g->nv) g->vsel = -1;
}
static void rg_select_path(rg_t *g, const char *path) {
    /* open every key above it, then select it */
    char p[PATHL]; strlcpy(p, path, sizeof p);
    for (char *s = p; *s; s++) if (*s == '\\') { *s = 0; set_exp(g, p, true); *s = '\\'; }
    strlcpy(g->cur, path, sizeof g->cur);
    g->vsel = -1; g->vscroll = 0;
    rg_rebuild(g);
    g->tscroll = MAX(0, g->tsel - 5);
}
static void parent_of(const char *path, char *par, int cap, const char **leaf) {
    strlcpy(par, path, cap);
    char *bs = strrchr(par, '\\');
    if (bs) { *bs = 0; *leaf = path + (bs - par) + 1; } else { par[0] = 0; *leaf = path; }
}
static void err(const char *t, const char *m) { msgbox(t, m, MBI_ERROR, MBX_OK, NULL, NULL); }
static rg_t *live(void *ctx) { window_t *w = ctx; return w && wm_alive(w) && w == rg_win ? w->data : NULL; }
static bool key_exists(const char *path) { HK h; if (!rk_open(path, false, &h)) return false; rk_close(h); return true; }

/* ---------------- copying a key (rename) ---------------- */
static void rk_copy(HK src, HK dst, int depth) {
    uint8_t *buf = kmalloc(DATAMAX);
    if (!buf) return;
    for (uint32_t i = 0; i < 100000; i++) {
        char nm[256]; uint32_t cc = sizeof nm, type = 0, sz = DATAMAX;
        int32_t e = pEnumVal(src, i, nm, &cc, NULL, &type, buf, &sz);
        if (e == E_NOMORE || (e && e != E_MORE)) break;
        if (!e) pSet(dst, nm, 0, type, buf, sz);
    }
    kfree(buf);
    if (depth > 30) return;
    char (*names)[128] = kmalloc(MAXKIDS * 128);
    if (!names) return;
    int n = rk_subkeys(src, names, MAXKIDS);
    for (int i = 0; i < n; i++) {
        HK s = 0, d = 0;
        if (pOpen(src, names[i], 0, 0x20019, &s) || !s) continue;
        if (!pCreate(dst, names[i], 0, NULL, 0, 0xF003F, NULL, &d, NULL) && d) { rk_copy(s, d, depth + 1); rk_close(d); }
        rk_close(s);
    }
    kfree(names);
}

/* ---------------- value editor ---------------- */
typedef struct { char key[PATHL], name[128]; uint32_t type; char text[1024]; bool hex; window_t *main; } vedit_t;
static bool parse_u64(const char *s, int base, uint64_t *out) {
    while (*s == ' ') s++;
    if ((s[0] == '0') && (s[1] == 'x' || s[1] == 'X')) { s += 2; base = 16; }
    uint64_t v = 0; bool any = false;
    for (; *s && *s != ' '; s++) {
        int d = isdigit(*s) ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 : (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : 99;
        if (d >= base) return false;
        v = v * base + d; any = true;
    }
    *out = v;
    return any;
}
static int parse_hex_bytes(const char *s, uint8_t *out, int cap) {
    int n = 0, hi = -1;
    for (; *s && n < cap; s++) {
        int d = isdigit(*s) ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 : (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
        if (d < 0) { if (hi >= 0) { out[n++] = hi; hi = -1; } continue; }
        if (hi < 0) hi = d; else { out[n++] = hi << 4 | d; hi = -1; }
    }
    if (hi >= 0 && n < cap) out[n++] = hi;
    return n;
}
static bool vedit_save(vedit_t *v) {
    HK h;
    if (!rk_open(v->key, false, &h)) { err("Edit Value", "The key no longer exists."); return false; }
    uint8_t *d = kmalloc(DATAMAX); uint32_t n = 0; bool ok = true;
    if (!d) { rk_close(h); return false; }
    if (v->type == T_SZ || v->type == T_EXPAND) { n = strlen(v->text) + 1; memcpy(d, v->text, n); }
    else if (v->type == T_MULTI) {
        for (const char *p = v->text; *p && n < DATAMAX - 3; p++) d[n++] = *p == ';' ? 0 : *p;
        if (n && d[n - 1]) d[n++] = 0;
        d[n++] = 0;
    } else if (v->type == T_DWORD || v->type == T_QWORD) {
        uint64_t x;
        if (!parse_u64(v->text, v->hex ? 16 : 10, &x) || (v->type == T_DWORD && x > 0xFFFFFFFFull)) ok = false;
        else { n = v->type == T_DWORD ? 4 : 8; for (uint32_t i = 0; i < n; i++) d[i] = (uint8_t)(x >> (8 * i)); }
    } else n = parse_hex_bytes(v->text, d, DATAMAX);
    if (!ok) err("Edit Value", v->type == T_DWORD ? "Enter a number from 0 to 4294967295 (hexadecimal FFFFFFFF)." : "Enter a whole number.");
    else if (pSet(h, v->name, 0, v->type, d, n)) { err("Edit Value", "The value could not be written."); ok = false; }
    kfree(d);
    rk_close(h);
    return ok;
}
static void vedit_paint(window_t *w) {
    vedit_t *v = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    draw_text(c, FONT_UI, 12, 12, "Value name:", T.text);
    draw_sunken_box(c, R(12, 30, c->w - 24, 22), T.face);
    draw_text_ellipsis(c, FONT_UI, 17, 34, c->w - 34, v->name[0] ? v->name : "(Default)", T.text);
    draw_text(c, FONT_UI, 12, 62, v->type == T_MULTI ? "Value data (separate the strings with ;):" : v->type == T_BINARY || v->type == T_NONE ? "Value data (hexadecimal bytes):" : "Value data:", T.text);
    if (!w->ui.focus) w->ui.focus = 1;                  /* the text box: the first widget */
    bool enter = ui_textbox(w, R(12, 80, (v->type == T_DWORD || v->type == T_QWORD) ? 200 : c->w - 24, 22), v->text, sizeof v->text);
    if (v->type == T_DWORD || v->type == T_QWORD) {
        draw_group(c, R(226, 62, c->w - 238, 66), "Base");
        bool was = v->hex;
        if (ui_radio(w, 240, 82, "Hexadecimal", v->hex)) v->hex = true;
        if (ui_radio(w, 240, 104, "Decimal", !v->hex)) v->hex = false;
        if (was != v->hex) {
            uint64_t x;
            if (parse_u64(v->text, was ? 16 : 10, &x)) {
                if (v->hex) { if (x >> 32) snprintf(v->text, sizeof v->text, "%x%08x", (unsigned)(x >> 32), (unsigned)x); else snprintf(v->text, sizeof v->text, "%x", (unsigned)x); }
                else snprintf(v->text, sizeof v->text, "%llu", (unsigned long long)x);
            }
        }
    }
    bool ok = ui_button_ex(w, R(c->w - 172, c->h - 34, 78, 24), "OK", true, false);
    if (ui_button(w, R(c->w - 86, c->h - 34, 78, 24), "Cancel")) { wm_destroy(w); return; }
    if (ok || enter) {
        if (vedit_save(v)) {
            rg_t *g = live(v->main);
            wm_destroy(w);
            if (g) { rg_load_values(g); g->win->dirty = true; }
        }
    }
}
static void vedit_free(window_t *w) { kfree(w->data); }
static void vedit_open(rg_t *g, const char *name) {
    HK h;
    if (!rk_open(g->cur, false, &h)) return;
    uint8_t *d = kmalloc(DATAMAX);
    if (!d) { rk_close(h); return; }
    uint32_t type = T_SZ, sz = DATAMAX;
    int32_t e = pQuery(h, name, NULL, &type, d, &sz);
    rk_close(h);
    if (e == 2) { type = T_SZ; sz = 0; }                      /* the default value, not set */
    else if (e) { kfree(d); err("Edit Value", e == E_MORE ? "This value is too large to edit here." : "The value could not be read."); return; }
    vedit_t *v = kzalloc(sizeof *v);
    strlcpy(v->key, g->cur, sizeof v->key); strlcpy(v->name, name, sizeof v->name); v->type = type; v->hex = true; v->main = g->win;
    if (type == T_SZ || type == T_EXPAND) { uint32_t k = 0; while (k < sz && k < sizeof v->text - 1 && d[k]) { v->text[k] = d[k]; k++; } v->text[k] = 0; }
    else if (type == T_MULTI) {
        uint32_t k = 0, o = 0;
        for (; k < sz && o < sizeof v->text - 1; k++) { if (!d[k]) { if (k + 1 < sz && d[k + 1]) v->text[o++] = ';'; } else v->text[o++] = d[k]; }
        v->text[o] = 0;
    } else if (type == T_DWORD && sz >= 4) snprintf(v->text, sizeof v->text, "%x", d[0] | d[1] << 8 | d[2] << 16 | (unsigned)d[3] << 24);
    else if (type == T_QWORD && sz >= 8) {
        unsigned lo = d[0] | d[1] << 8 | d[2] << 16 | (unsigned)d[3] << 24, hi = d[4] | d[5] << 8 | d[6] << 16 | (unsigned)d[7] << 24;
        if (hi) snprintf(v->text, sizeof v->text, "%x%08x", hi, lo); else snprintf(v->text, sizeof v->text, "%x", lo);
    } else { int o = 0; for (uint32_t k = 0; k < sz && o < (int)sizeof v->text - 4; k++) o += snprintf(v->text + o, sizeof v->text - o, "%02x ", d[k]); if (o) v->text[o - 1] = 0; }
    kfree(d);
    static const char *titles[] = { "Edit Binary Value", "Edit String", "Edit String", "Edit Binary Value", "Edit DWORD (32-bit) Value" };
    const char *t = type < 5 ? titles[type] : type == T_MULTI ? "Edit Multi-String" : type == T_QWORD ? "Edit QWORD (64-bit) Value" : "Edit Binary Value";
    bool num = type == T_DWORD || type == T_QWORD;
    window_t *w = wm_create(t, -1, -1, num ? 400 : 440, num ? 176 : 156, WF_NO_MAX | WF_NO_MIN);
    w->data = v; w->paint = vedit_paint; w->destroy = vedit_free; w->icon = ICON_SYS_FILE;
    w->owner = g->win; w->flags |= WF_MODAL;
    wm_center(w);
}

/* ---------------- commands ---------------- */
enum { RG_IMPORT = 1, RG_EXPORT, RG_EXIT, RG_NEWKEY, RG_NEWSZ, RG_NEWBIN, RG_NEWDW, RG_NEWQW, RG_NEWMULTI, RG_NEWEXP,
       RG_MODIFY, RG_RENAME, RG_DELETE, RG_FIND, RG_FINDNEXT, RG_COPYNAME, RG_REFRESH, RG_ABOUT, RG_TOGGLE };
static int pending_type;
static void newkey_cb(void *ctx, const char *name) {
    rg_t *g = live(ctx);
    if (!g || !name || !*name) return;
    if (strchr(name, '\\')) { err("Registry Editor", "A key name cannot contain a backslash."); return; }
    char p[PATHL]; snprintf(p, sizeof p, "%s\\%s", g->cur, name);
    if (key_exists(p)) { err("Error Creating Key", "The key already exists."); return; }
    HK h;
    if (!rk_open(p, true, &h)) { err("Error Creating Key", "The key could not be created."); return; }
    rk_close(h);
    set_exp(g, g->cur, true);
    rg_select_path(g, p);
    g->win->dirty = true;
}
static void newval_cb(void *ctx, const char *name) {
    rg_t *g = live(ctx);
    if (!g || !name || !*name) return;
    HK h;
    if (!rk_open(g->cur, false, &h)) return;
    uint32_t t, sz = 0; uint8_t z[8] = { 0 };
    if (!pQuery(h, name, NULL, &t, NULL, &sz)) { rk_close(h); err("Error Creating Value", "A value with this name already exists."); return; }
    int type = pending_type;
    uint32_t n = type == T_DWORD ? 4 : type == T_QWORD ? 8 : type == T_MULTI ? 2 : type == T_BINARY ? 0 : 1;
    int32_t e = pSet(h, name, 0, type, z, n);
    rk_close(h);
    if (e) { err("Error Creating Value", "The value could not be created."); return; }
    rg_load_values(g);
    for (int i = 0; i < g->nv; i++) if (!strcasecmp(g->vals[i].name, name)) g->vsel = i;
    g->pane = 1;
    g->win->dirty = true;
}
static void renval_cb(void *ctx, const char *name) {
    rg_t *g = live(ctx);
    if (!g || !name || !*name || g->vsel < 0 || g->vsel >= g->nv) return;
    char old[128]; strlcpy(old, g->vals[g->vsel].name, sizeof old);
    if (!strcmp(old, name)) return;
    HK h;
    if (!rk_open(g->cur, false, &h)) return;
    uint8_t *d = kmalloc(DATAMAX); uint32_t t = 0, sz = DATAMAX, t2, sz2 = 0;
    if (!d) { rk_close(h); return; }
    if (strcasecmp(old, name) && !pQuery(h, name, NULL, &t2, NULL, &sz2)) err("Error Renaming Value", "A value with this name already exists.");
    else if (pQuery(h, old, NULL, &t, d, &sz)) err("Error Renaming Value", "The value could not be read.");
    else if (pSet(h, name, 0, t, d, sz)) err("Error Renaming Value", "The value could not be written.");
    else if (strcasecmp(old, name)) pDelVal(h, old);
    kfree(d);
    rk_close(h);
    rg_load_values(g);
    for (int i = 0; i < g->nv; i++) if (!strcasecmp(g->vals[i].name, name)) g->vsel = i;
    g->win->dirty = true;
}
static void renkey_cb(void *ctx, const char *name) {
    rg_t *g = live(ctx);
    if (!g || !name || !*name) return;
    if (strchr(name, '\\')) { err("Registry Editor", "A key name cannot contain a backslash."); return; }
    char par[PATHL]; const char *leaf;
    parent_of(g->cur, par, sizeof par, &leaf);
    if (!strcmp(leaf, name)) return;
    char np[PATHL]; snprintf(np, sizeof np, "%s\\%s", par, name);
    if (strcasecmp(leaf, name) && key_exists(np)) { err("Error Renaming Key", "A key with this name already exists."); return; }
    char tmp[PATHL]; snprintf(tmp, sizeof tmp, "%s\\%s.renaming", par, leaf);
    HK src, ph, dst;
    if (!rk_open(par, false, &ph)) return;
    if (!rk_open(g->cur, false, &src)) { rk_close(ph); return; }
    bool ok = false;
    /* through a temporary name, so a change of case alone works too */
    if (rk_open(tmp, true, &dst)) {
        rk_copy(src, dst, 0); rk_close(dst); rk_close(src); src = 0;
        pDelTree(ph, leaf);
        if (rk_open(tmp, false, &src) && rk_open(np, true, &dst)) {
            rk_copy(src, dst, 0); rk_close(dst); rk_close(src); src = 0;
            char tl[160]; snprintf(tl, sizeof tl, "%s.renaming", leaf);
            pDelTree(ph, tl);
            ok = true;
        }
    }
    if (src) rk_close(src);
    rk_close(ph);
    if (!ok) err("Error Renaming Key", "The key could not be renamed.");
    rg_select_path(g, ok ? np : par);
    g->win->dirty = true;
}
static void delkey_answer(void *ctx, int r) {
    rg_t *g = live(ctx);
    if (!g || r != IDYES) return;
    char par[PATHL]; const char *leaf;
    parent_of(g->cur, par, sizeof par, &leaf);
    HK ph;
    if (!par[0] || !rk_open(par, false, &ph)) return;
    int32_t e = pDelTree(ph, leaf);
    rk_close(ph);
    if (e) err("Error Deleting Key", "The key could not be deleted.");
    rg_select_path(g, par);
    g->win->dirty = true;
}
static void delval_answer(void *ctx, int r) {
    rg_t *g = live(ctx);
    if (!g || r != IDYES || g->vsel < 0 || g->vsel >= g->nv) return;
    HK h;
    if (!rk_open(g->cur, false, &h)) return;
    pDelVal(h, g->vals[g->vsel].name);
    rk_close(h);
    rg_load_values(g);
    g->vsel = MIN(g->vsel, g->nv - 1);
    g->win->dirty = true;
}

/* ---------------- find ---------------- */
static bool has_text(const char *hay, const char *needle) {
    int nl = strlen(needle);
    for (const char *h = hay; *h; h++) if (!strncasecmp(h, needle, nl)) return true;
    return false;
}
typedef struct { const char *q; int want, seen, budget; char path[PATHL], val[128]; } find_t;
static bool find_in(find_t *f, const char *path, HK h, int depth) {
    if (--f->budget < 0) return false;
    uint8_t *buf = kmalloc(2048);
    if (buf) {
        for (uint32_t i = 0; i < 100000; i++) {
            char nm[256]; uint32_t cc = sizeof nm, type = 0, sz = 2048;
            int32_t e = pEnumVal(h, i, nm, &cc, NULL, &type, buf, &sz);
            if (e == E_NOMORE || (e && e != E_MORE)) break;
            bool m = has_text(nm, f->q);
            if (!m && !e && (type == T_SZ || type == T_EXPAND) && sz) { buf[MIN(sz, 2047u)] = 0; m = has_text((char *)buf, f->q); }
            if (m && f->seen++ == f->want) { strlcpy(f->path, path, PATHL); strlcpy(f->val, nm, sizeof f->val); kfree(buf); return true; }
        }
        kfree(buf);
    }
    if (depth > 30) return false;
    char (*names)[128] = kmalloc(MAXKIDS * 128);
    if (!names) return false;
    int n = rk_subkeys(h, names, MAXKIDS);
    bool found = false;
    for (int i = 0; i < n && !found && f->budget > 0; i++) {
        char cp[PATHL]; snprintf(cp, sizeof cp, "%s\\%s", path, names[i]);
        if (has_text(names[i], f->q) && f->seen++ == f->want) { strlcpy(f->path, cp, PATHL); f->val[0] = 0; found = true; break; }
        HK c = 0;
        if (pOpen(h, names[i], 0, 0x20019, &c) || !c) continue;
        found = find_in(f, cp, c, depth + 1);
        rk_close(c);
    }
    kfree(names);
    return found;
}
static void rg_find_next(rg_t *g) {
    if (!g->find[0]) return;
    find_t *f = kzalloc(sizeof *f);
    if (!f) return;
    f->q = g->find; f->want = g->find_n; f->budget = 40000;
    bool found = false;
    for (unsigned r = 0; r < ARRAY_LEN(roots) && !found; r++) {
        if (r == 0) continue;                                     /* HKCR is HKLM\SOFTWARE\Classes: searched there */
        found = find_in(f, roots[r].name, roots[r].h, 0);
    }
    if (found) {
        g->find_n++;
        rg_select_path(g, f->path);
        g->vsel = -1;
        if (f->val[0]) for (int i = 0; i < g->nv; i++) if (!strcasecmp(g->vals[i].name, f->val)) { g->vsel = i; g->pane = 1; }
    } else {
        char m[200]; snprintf(m, sizeof m, g->find_n ? "Finished searching the registry: no more matches for \"%s\"." : "Cannot find \"%s\" in the registry.", g->find);
        msgbox("Registry Editor", m, MBI_INFO, MBX_OK, NULL, NULL);
        g->find_n = 0;
    }
    kfree(f);
    g->win->dirty = true;
}
static void find_cb(void *ctx, const char *q) {
    rg_t *g = live(ctx);
    if (!g || !q || !*q) return;
    strlcpy(g->find, q, sizeof g->find); g->find_n = 0;
    rg_find_next(g);
}

/* ---------------- .reg files ---------------- */
typedef struct { char *b; int n, cap; bool bad; } sb_t;
static void sb_put(sb_t *s, const char *t, int l) {
    if (s->bad) return;
    if (s->n + l + 1 > s->cap) {
        int nc = MAX(s->cap * 2, s->n + l + 4096);
        char *nb = krealloc(s->b, nc);
        if (!nb) { s->bad = true; return; }
        s->b = nb; s->cap = nc;
    }
    memcpy(s->b + s->n, t, l); s->n += l; s->b[s->n] = 0;
}
static void sb_s(sb_t *s, const char *t) { sb_put(s, t, strlen(t)); }
static void sb_quoted(sb_t *s, const char *t, int n) {
    sb_s(s, "\"");
    for (int i = 0; i < n && t[i]; i++) { if (t[i] == '\\' || t[i] == '"') sb_s(s, "\\"); sb_put(s, t + i, 1); }
    sb_s(s, "\"");
}
static void export_key(sb_t *s, const char *path, HK h, int depth) {
    sb_s(s, "\r\n["); sb_s(s, path); sb_s(s, "]\r\n");
    uint8_t *buf = kmalloc(DATAMAX);
    if (buf) {
        for (uint32_t i = 0; i < 100000; i++) {
            char nm[256]; uint32_t cc = sizeof nm, type = 0, sz = DATAMAX;
            int32_t e = pEnumVal(h, i, nm, &cc, NULL, &type, buf, &sz);
            if (e == E_NOMORE || (e && e != E_MORE)) break;
            if (e) continue;
            if (nm[0]) sb_quoted(s, nm, strlen(nm)); else sb_s(s, "@");
            char t[40];
            if (type == T_SZ) { sb_s(s, "="); sb_quoted(s, (char *)buf, sz); }
            else if (type == T_DWORD && sz == 4) { snprintf(t, sizeof t, "=dword:%08x", buf[0] | buf[1] << 8 | buf[2] << 16 | (unsigned)buf[3] << 24); sb_s(s, t); }
            else {
                if (type == T_BINARY) sb_s(s, "=hex:"); else { snprintf(t, sizeof t, "=hex(%x):", type); sb_s(s, t); }
                for (uint32_t k = 0; k < sz; k++) { snprintf(t, sizeof t, k + 1 < sz ? "%02x," : "%02x", buf[k]); sb_s(s, t); if (k % 24 == 23 && k + 1 < sz) sb_s(s, "\\\r\n  "); }
            }
            sb_s(s, "\r\n");
        }
        kfree(buf);
    }
    if (depth > 30) return;
    char (*names)[128] = kmalloc(MAXKIDS * 128);
    if (!names) return;
    int n = rk_subkeys(h, names, MAXKIDS);
    for (int i = 0; i < n && !s->bad; i++) {
        HK c = 0;
        if (pOpen(h, names[i], 0, 0x20019, &c) || !c) continue;
        char cp[PATHL]; snprintf(cp, sizeof cp, "%s\\%s", path, names[i]);
        export_key(s, cp, c, depth + 1);
        rk_close(c);
    }
    kfree(names);
}
static char export_from[PATHL];
static void export_cb(void *ctx, const char *file) {
    (void)ctx;
    if (!file || !*file) return;
    char path[400]; strlcpy(path, file, sizeof path);
    if (!str_ends_with_ci(path, ".reg")) strlcat(path, ".reg", sizeof path);
    sb_t s = { 0 };
    sb_s(&s, "REGEDIT4\r\n");
    if (export_from[0]) {
        HK h;
        if (rk_open(export_from, false, &h)) { export_key(&s, export_from, h, 0); rk_close(h); }
    } else {
        for (unsigned r = 1; r < ARRAY_LEN(roots); r++) export_key(&s, roots[r].name, roots[r].h, 0);
    }
    sb_s(&s, "\r\n");
    if (s.bad || !vfs_write_file(path, s.b, s.n)) err("Export Registry File", "The file could not be written.");
    else notify_balloon("Registry Editor", "The registry was exported.");
    kfree(s.b);
}

static void unescape(char *s) { char *o = s; for (; *s; s++) { if (*s == '\\' && s[1]) s++; *o++ = *s; } *o = 0; }
/* the .reg file's text: keys and values added, or -1 */
static int import_text(const uint8_t *raw, uint32_t len, char *msg, int cap) {
    char *t = kmalloc(len + 2);
    if (!t) { strlcpy(msg, "Not enough memory.", cap); return -1; }
    uint32_t n = 0;
    if (len >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) { for (uint32_t i = 2; i + 1 < len; i += 2) if (raw[i] || raw[i + 1]) t[n++] = raw[i + 1] ? '?' : raw[i]; }
    else { for (uint32_t i = 0; i < len; i++) if (raw[i]) t[n++] = raw[i]; }
    t[n] = 0;
    char *p = t;
    if (n >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) p += 3;
    bool v5 = !strncmp(p, "Windows Registry Editor Version 5", 33);
    if (!v5 && strncmp(p, "REGEDIT4", 8)) { kfree(t); strlcpy(msg, "This is not a registry file. Registry files start with REGEDIT4 or \"Windows Registry Editor Version 5.00\".", cap); return -1; }
    char *line = kmalloc(65536);
    uint8_t *data = kmalloc(DATAMAX);
    if (!line || !data) { kfree(t); kfree(line); kfree(data); strlcpy(msg, "Not enough memory.", cap); return -1; }
    HK cur = 0; int count = 0, bad = 0;
    while (*p) {
        /* one logical line: lines ending in a backslash continue */
        int l = 0;
        for (;;) {
            char *e = p; while (*e && *e != '\n') e++;
            char *end = e; if (end > p && end[-1] == '\r') end--;
            bool cont = end > p && end[-1] == '\\' && (l > 0 || *p != '[');
            int k = (int)(end - p) - (cont ? 1 : 0);
            if (l + k < 65535) { memcpy(line + l, p, k); l += k; }
            p = *e ? e + 1 : e;
            if (!cont || !*p) break;
            while (*p == ' ' || *p == '\t') p++;
        }
        line[l] = 0;
        char *s = line; while (*s == ' ' || *s == '\t') s++;
        if (*s == '[') {
            char *e = strrchr(s, ']'); if (!e) { bad++; continue; }
            *e = 0; s++;
            rk_close(cur); cur = 0;
            if (*s == '-') {
                char par[PATHL]; const char *leaf; HK ph;
                parent_of(s + 1, par, sizeof par, &leaf);
                if (par[0] && rk_open(par, false, &ph)) { pDelTree(ph, leaf); rk_close(ph); count++; }
            } else if (!rk_open(s, true, &cur)) { cur = 0; bad++; }
            else count++;
            continue;
        }
        if (!cur || (*s != '"' && *s != '@')) continue;
        char name[256]; int k = 0;
        if (*s == '@') s++;
        else {
            s++;
            while (*s && *s != '"' && k < 255) { if (*s == '\\' && s[1]) s++; name[k++] = *s++; }
            if (*s == '"') s++;
        }
        name[k] = 0;
        while (*s == ' ') s++;
        if (*s != '=') { bad++; continue; }
        s++;
        while (*s == ' ') s++;
        uint32_t type = T_SZ, dn = 0;
        if (*s == '-') { pDelVal(cur, name); count++; continue; }
        if (*s == '"') {
            s++; char *e = s + strlen(s);
            while (e > s && e[-1] != '"') e--;
            if (e > s) e[-1] = 0;
            unescape(s);
            dn = MIN((uint32_t)strlen(s) + 1, (uint32_t)DATAMAX); memcpy(data, s, dn); data[dn - 1] = 0;
        } else if (!strncasecmp(s, "dword:", 6)) {
            uint64_t x; if (!parse_u64(s + 6, 16, &x)) { bad++; continue; }
            type = T_DWORD; dn = 4; for (int i = 0; i < 4; i++) data[i] = (uint8_t)(x >> (8 * i));
        } else if (!strncasecmp(s, "hex", 3)) {
            s += 3; type = T_BINARY;
            if (*s == '(') { uint64_t x = 0; char *e = strchr(s, ')'); if (!e) { bad++; continue; } *e = 0; parse_u64(s + 1, 16, &x); type = (uint32_t)x; s = e + 1; }
            if (*s == ':') s++;
            dn = parse_hex_bytes(s, data, DATAMAX);
            if (v5 && (type == T_EXPAND || type == T_MULTI)) { uint32_t o = 0; for (uint32_t i = 0; i + 1 < dn; i += 2) data[o++] = data[i + 1] ? '?' : data[i]; dn = o; }
        } else { bad++; continue; }
        if (pSet(cur, name, 0, type, data, dn)) bad++; else count++;
    }
    rk_close(cur);
    kfree(line); kfree(data); kfree(t);
    if (bad) snprintf(msg, cap, "%d key(s) and value(s) were added; %d line(s) could not be imported.", count, bad);
    else snprintf(msg, cap, "The keys and values were successfully added to the registry (%d).", count);
    return count;
}
static void do_import(const char *file) {
    if (!rk_bind()) return;
    uint32_t len = 0;
    uint8_t *raw = vfs_read_file(file, &len);
    if (!raw) { err("Import Registry File", "The file could not be read."); return; }
    char msg[300], desc[96];
    snprintf(desc, sizeof desc, "Before importing %s", path_basename(file));
    restore_point_create(desc, msg, sizeof msg);
    int r = import_text(raw, len, msg, sizeof msg);
    kfree(raw);
    msgbox("Registry Editor", msg, r < 0 ? MBI_ERROR : MBI_INFO, MBX_OK, NULL, NULL);
    if (rg_win && wm_alive(rg_win)) { rg_t *g = rg_win->data; rg_rebuild(g); rg_win->dirty = true; }
}
static void import_cb(void *ctx, const char *file) { (void)ctx; if (file && *file) do_import(file); }
static char import_path[400];
static void import_answer(void *ctx, int r) { (void)ctx; if (r == IDYES) do_import(import_path); }
void regedit_import(const char *path) {
    if (policy_blocked("pol_noregedit")) return;
    strlcpy(import_path, path, sizeof import_path);
    char m[600];
    snprintf(m, sizeof m, "Adding information can unintentionally change or delete values and cause components to stop working correctly.\n\nAre you sure you want to add the information in %s to the registry?", path_basename(path));
    msgbox("Registry Editor", m, MBI_WARNING, MBX_YESNO, import_answer, NULL);
}

static void rg_cmd(window_t *w, int id) {
    rg_t *g = w->data;
    bool onval = g->pane == 1 && g->vsel >= 0 && g->vsel < g->nv;
    bool haskey = g->cur[0] != 0;
    bool hive = haskey && !strchr(g->cur, '\\');
    switch (id) {
    case RG_IMPORT: file_dialog_win("Import Registry File", USER_DOCS, false, ".reg", import_cb, NULL); break;
    case RG_EXPORT: {
        strlcpy(export_from, g->cur, sizeof export_from);
        char init[300]; const char *leaf = strrchr(g->cur, '\\');
        snprintf(init, sizeof init, "%s\\%s.reg", USER_DOCS, haskey ? (leaf ? leaf + 1 : g->cur) : "Registry");
        file_dialog_win("Export Registry File", init, true, ".reg", export_cb, NULL);
        break;
    }
    case RG_EXIT: wm_close(w); return;
    case RG_NEWKEY: if (haskey) input_box("New Key", "Name of the new key:", "New Key #1", newkey_cb, w); break;
    case RG_NEWSZ: case RG_NEWBIN: case RG_NEWDW: case RG_NEWQW: case RG_NEWMULTI: case RG_NEWEXP:
        if (!haskey) break;
        pending_type = id == RG_NEWSZ ? T_SZ : id == RG_NEWBIN ? T_BINARY : id == RG_NEWDW ? T_DWORD : id == RG_NEWQW ? T_QWORD : id == RG_NEWMULTI ? T_MULTI : T_EXPAND;
        input_box("New Value", "Name of the new value:", "New Value #1", newval_cb, w);
        break;
    case RG_MODIFY: if (onval) vedit_open(g, g->vals[g->vsel].name); break;
    case RG_RENAME:
        if (onval) { if (!g->vals[g->vsel].name[0]) err("Registry Editor", "The default value cannot be renamed."); else input_box("Rename Value", "New name:", g->vals[g->vsel].name, renval_cb, w); }
        else if (haskey && !hive) { const char *leaf = strrchr(g->cur, '\\'); input_box("Rename Key", "New name:", leaf ? leaf + 1 : g->cur, renkey_cb, w); }
        break;
    case RG_DELETE:
        if (onval) { if (g->vals[g->vsel].notset) break; msgbox("Confirm Value Delete", "Deleting certain registry values could cause system instability. Are you sure you want to permanently delete this value?", MBI_WARNING, MBX_YESNO, delval_answer, w); }
        else if (haskey && !hive) msgbox("Confirm Key Delete", "Are you sure you want to permanently delete this key and all of its subkeys?", MBI_WARNING, MBX_YESNO, delkey_answer, w);
        else if (hive) err("Registry Editor", "The top-level keys cannot be deleted.");
        break;
    case RG_FIND: input_box("Find", "Find what (key names, value names and string data):", g->find, find_cb, w); break;
    case RG_FINDNEXT: if (g->find[0]) rg_find_next(g); else input_box("Find", "Find what:", "", find_cb, w); break;
    case RG_COPYNAME: { char b[PATHL + 12]; snprintf(b, sizeof b, "Computer%s%s", g->cur[0] ? "\\" : "", g->cur); clip_set_text(b); break; }
    case RG_REFRESH: rg_rebuild(g); break;
    case RG_TOGGLE:
        if (g->tsel > 0 && g->tsel < g->nn && g->nodes[g->tsel].kids) { set_exp(g, g->cur, !g->nodes[g->tsel].open); rg_rebuild(g); }
        break;
    case RG_ABOUT: msgbox("About Registry Editor", "Registry Editor\n" OS_NAME " " OS_VERSION "\n\nThe registry holds the settings of Windows programs. It is kept in C:\\WRLD\\registry.dat.", MBI_INFO, MBX_OK, NULL, NULL); break;
    }
    w->dirty = true;
}
static void rg_popup(void *ctx, int id) { window_t *w = ctx; if (wm_alive(w)) rg_cmd(w, id); }

static void val_cell(void *ctx, int row, int col, char *buf, int cap) {
    rg_t *g = ctx; rval_t *v = &g->vals[row];
    if (col == 0) strlcpy(buf, v->name[0] ? v->name : "(Default)", cap);
    else if (col == 1) strlcpy(buf, type_name(v->type), cap);
    else strlcpy(buf, v->shown, cap);
}
static int val_icon(void *ctx, int row) { rg_t *g = ctx; uint32_t t = g->vals[row].type; return t == T_SZ || t == T_EXPAND || t == T_MULTI ? ICON_TEXT_FILE : ICON_SYS_FILE; }

static void rg_paint(window_t *w) {
    rg_t *g = w->data; canvas_t *c = w->surf; ui_t *u = &w->ui;
    gfx_clear(c, T.face);
    /* address bar */
    draw_sunken_box(c, R(4, 4, c->w - 8, 22), T.window_bg);
    char addr[PATHL + 12]; snprintf(addr, sizeof addr, "Computer%s%s", g->cur[0] ? "\\" : "", g->cur);
    draw_text_ellipsis(c, FONT_UI, 10, 8, c->w - 20, addr, T.text);
    int top = 30, bot = c->h - 22;
    int tw = MAX(200, c->w * 32 / 100);
    rect_t tr = R(4, top, tw, bot - top - 2), vr = R(tw + 8, top, c->w - tw - 12, bot - top - 2);
    if (u->pressed || u->rpressed) { if (pt_in(tr, u->mx, u->my)) g->pane = 0; else if (pt_in(vr, u->mx, u->my)) g->pane = 1; }
    int ev = adm_tree(w, tr, g->nodes, g->nn, &g->tsel, &g->tscroll);
    if (g->tsel >= 0 && g->tsel < g->nn && strcasecmp(g->paths[g->tsel], g->cur)) {
        strlcpy(g->cur, g->paths[g->tsel], sizeof g->cur);
        g->vsel = -1; g->vscroll = 0;
        rg_load_values(g);
    }
    if (ev == ADM_TOGGLE) { rg_cmd(w, RG_TOGGLE); return; }
    if (ev == ADM_CONTEXT) {
        bool has = g->cur[0], sub = has && strchr(g->cur, '\\');
        menu_item_t mi[] = { { g->tsel >= 0 && g->tsel < g->nn && g->nodes[g->tsel].open ? "Collapse" : "Expand", RG_TOGGLE, 0 }, { "-", 0, 0 },
            { "New Key", RG_NEWKEY, has ? 0 : MI_DISABLED }, { "Find...", RG_FIND, 0 }, { "-", 0, 0 },
            { "Delete", RG_DELETE, sub ? 0 : MI_DISABLED }, { "Rename", RG_RENAME, sub ? 0 : MI_DISABLED }, { "-", 0, 0 },
            { "Export", RG_EXPORT, 0 }, { "Copy Key Name", RG_COPYNAME, 0 } };
        int x, y; adm_mouse_screen(w, &x, &y);
        popup_menu(x, y, mi, ARRAY_LEN(mi), rg_popup, w);
    }
    static const adm_col_t cols[] = { { "Name", 190 }, { "Type", 130 }, { "Data", 0 } };
    if (g->cur[0]) {
        int e = adm_table(w, vr, cols, 3, g->nv, val_cell, val_icon, g, &g->vsel, &g->vscroll);
        if (e == ADM_ACTIVATE && g->vsel >= 0) rg_cmd(w, RG_MODIFY);
        if (e == ADM_CONTEXT) {
            int x, y; adm_mouse_screen(w, &x, &y);
            if (g->vsel >= 0 && g->vsel < g->nv) {
                static const menu_item_t mi[] = { { "Modify...", RG_MODIFY, 0 }, { "-", 0, 0 }, { "Delete", RG_DELETE, 0 }, { "Rename", RG_RENAME, 0 } };
                popup_menu(x, y, mi, ARRAY_LEN(mi), rg_popup, w);
            } else {
                static const menu_item_t mi[] = { { "New Key", RG_NEWKEY, 0 }, { "-", 0, 0 }, { "New String Value", RG_NEWSZ, 0 }, { "New Binary Value", RG_NEWBIN, 0 },
                    { "New DWORD (32-bit) Value", RG_NEWDW, 0 }, { "New QWORD (64-bit) Value", RG_NEWQW, 0 }, { "New Multi-String Value", RG_NEWMULTI, 0 }, { "New Expandable String Value", RG_NEWEXP, 0 } };
                popup_menu(x, y, mi, ARRAY_LEN(mi), rg_popup, w);
            }
        }
    } else {
        draw_sunken_box(c, vr, T.window_bg);
        draw_text_wrapped(c, FONT_UI, vr.x + 14, vr.y + 14, vr.w - 28, "Select a key on the left to see its values. The registry holds the settings Windows programs keep; changes are saved at once.", T.gray_text, 2);
    }
    hline(c, 0, bot, c->w, T.face_dark);
    char st[96]; snprintf(st, sizeof st, "%d value(s)", g->cur[0] ? g->nv : 0);
    draw_text(c, FONT_UI, 8, bot + 4, st, T.text);
}
static void rg_key(window_t *w, key_event_t *e) {
    if (!e->pressed) return;
    rg_t *g = w->data;
    bool ctrl = e->mods & MOD_CTRL;
    if (e->key == KEY_DELETE) rg_cmd(w, RG_DELETE);
    else if (e->key == KEY_F2) rg_cmd(w, RG_RENAME);
    else if (e->key == KEY_F3) rg_cmd(w, RG_FINDNEXT);
    else if (e->key == KEY_F5) rg_cmd(w, RG_REFRESH);
    else if (ctrl && (e->ch == 'f' || e->ch == 'F' || e->ch == 6)) rg_cmd(w, RG_FIND);
    else if (e->key == KEY_TAB) { g->pane = !g->pane; }
}
static const menu_t rg_menus[] = {
    { "File", { { "Import...", RG_IMPORT, 0 }, { "Export...", RG_EXPORT, 0 }, { "-", 0, 0 }, { "Exit", RG_EXIT, 0 }, { NULL } } },
    { "Edit", { { "New Key", RG_NEWKEY, 0 }, { "New String Value", RG_NEWSZ, 0 }, { "New Binary Value", RG_NEWBIN, 0 }, { "New DWORD (32-bit) Value", RG_NEWDW, 0 },
                { "New QWORD (64-bit) Value", RG_NEWQW, 0 }, { "New Multi-String Value", RG_NEWMULTI, 0 }, { "New Expandable String Value", RG_NEWEXP, 0 }, { "-", 0, 0 },
                { "Modify...", RG_MODIFY, 0 }, { "Delete\tDel", RG_DELETE, 0 }, { "Rename\tF2", RG_RENAME, 0 }, { "-", 0, 0 },
                { "Copy Key Name", RG_COPYNAME, 0 }, { "-", 0, 0 }, { "Find...\tCtrl+F", RG_FIND, 0 }, { "Find Next\tF3", RG_FINDNEXT, 0 }, { NULL } } },
    { "View", { { "Refresh\tF5", RG_REFRESH, 0 }, { NULL } } },
    { "Help", { { "About Registry Editor", RG_ABOUT, 0 }, { NULL } } },
};
static void rg_destroy(window_t *w) {
    rg_t *g = w->data;
    kfree(g->nodes); kfree(g->paths); kfree(g->exp); kfree(g->vals); kfree(g);
    rg_win = NULL;
}
void regedit_open(void) {
    if (policy_blocked("pol_noregedit")) return;
    if (rg_win && wm_alive(rg_win)) { wm_focus(rg_win); return; }
    if (!rk_bind()) { err("Registry Editor", "The registry functions are missing from this kernel."); return; }
    rg_t *g = kzalloc(sizeof *g);
    if (!g) return;
    g->nodes = kmalloc(MAXN * sizeof *g->nodes);
    g->paths = kmalloc(MAXN * PATHL);
    g->exp = kmalloc(MAXEXP * PATHL);
    g->vals = kmalloc(MAXV * sizeof *g->vals);
    if (!g->nodes || !g->paths || !g->exp || !g->vals) {
        kfree(g->nodes); kfree(g->paths); kfree(g->exp); kfree(g->vals); kfree(g);
        msgbox("Registry Editor", "Not enough memory.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    g->vsel = -1;
    window_t *w = wm_create("Registry Editor", -1, -1, MIN(860, SCREEN_W - 40), MIN(560, SCREEN_H - 80), WF_RESIZABLE);
    g->win = w;
    w->data = g; w->paint = rg_paint; w->key = rg_key; w->menu_cmd = rg_cmd; w->destroy = rg_destroy;
    w->icon = ICON_SYS_FILE; w->min_w = 560; w->min_h = 340;
    w->menus = kmalloc(sizeof rg_menus); memcpy(w->menus, rg_menus, sizeof rg_menus); w->nmenus = ARRAY_LEN(rg_menus);
    rect_t cr = wm_client_rect(w); wm_resize_client(w, cr.w, cr.h);
    rg_win = w;
    rg_rebuild(g);
}
