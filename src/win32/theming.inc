/* uxtheme.dll (visual styles) and shcore DPI APIs. The WRLD desktop visual
 * styles act as the theme engine: theme handles, class/part queries, real
 * themed drawing into DCs, and memory-backed buffered paint. Parts/classes the
 * engine does not render fail with E_NOTIMPL/E_PROPERTYNOTSUPPORTED so
 * callers fall back to classic drawing instead of getting a fake success. */
typedef int32_t HRESULT;
#define UX_OK ((HRESULT)0)
#define UX_E_NOTIMPL ((HRESULT)(int32_t)0x80004001u)
#define UX_E_INVALIDARG ((HRESULT)(int32_t)0x80070057u)
#define UX_E_HANDLE ((HRESULT)(int32_t)0x80070006u)
#define UX_E_PROPNOTSUPPORTED ((HRESULT)(int32_t)0x80070032u)
#define UX_S_FALSE ((HRESULT)1)
#define UX_E_PENDING ((HRESULT)(int32_t)0x8000000Au)

typedef struct {
    uint32_t magic;
    char cls[48];
    uint64_t hwnd;
    w32_proc_t *owner;
    char app[48], sub[64];
    uint32_t gen;
} ux_theme_t;
#define UXT_MAGIC 0x55585448u
static ux_theme_t ux_themes[64];
static DWORD ux_app_props = 7;                /* STAP_ALLOW_NONCLIENT|CONTROLS|WEBCONTENT */
static bool ux_enabled = true;

static ux_theme_t *UXT(void *h) {
    if (!h) return NULL;
    ux_theme_t *t = (ux_theme_t *)h;
    for (unsigned i = 0; i < ARRAY_LEN(ux_themes); i++) if (t == &ux_themes[i] && t->magic == UXT_MAGIC) return t;
    return NULL;
}
static const char *ux_class_ctl(w32win_t *w) {
    if (!w) return NULL;
    if (w->ctl == CTL_BUTTON) return "BUTTON";
    if (w->ctl == CTL_EDIT) return "EDIT";
    if (w->ctl == CTL_COMBO) return "COMBOBOX";
    if (w->ctl == CTL_SCROLLBAR) return "SCROLLBAR";
    if (w->ctl == CTL_LISTVIEW) return "LISTVIEW";
    if (w->ctl == CTL_TAB) return "TAB";
    if (w->ctl == CTL_HEADER) return "HEADER";
    if (w->ctl == CTL_PROGRESS) return "PROGRESS";
    if (w->ctl == CTL_TRACKBAR) return "TRACKBAR";
    if (w->ctl == CTL_TOOLBAR) return "TOOLBAR";
    if (w->ctl == CTL_STATUS) return "STATUS";
    if (w->ctl == CTL_TOOLTIP) return "TOOLTIP";
    if (w->ctl == CTL_TREE) return "TREEVIEW";
    if (w->cls) return w->cls->name;
    return "WINDOW";
}
static void ux_upper(char *d, const char *s, int cap) {
    int i = 0;
    for (; s && s[i] && i < cap - 1; i++) { char c = s[i]; if (c >= 'a' && c <= 'z') c -= 32; d[i] = c; }
    d[i] = 0;
}
static bool ux_class_supported(const char *c) {
    static const char *const names[] = { "BUTTON", "EDIT", "COMBOBOX", "SCROLLBAR", "TAB", "HEADER", "PROGRESS",
        "TRACKBAR", "LISTVIEW", "TOOLBAR", "TOOLTIP", "STATUS", "MENU", "WINDOW", "TREEVIEW", "SPIN", "REBAR", "LINK" };
    for (unsigned i = 0; i < ARRAY_LEN(names); i++) if (!strcmp(c, names[i])) return true;
    return false;
}
static void ux_theme_attach(w32win_t *w, ux_theme_t *t) {
    if (!w) return;
    ux_theme_t *old = UXT((void *)w->theme_handle);
    if (old && old != t) { old->magic = 0; }
    w->theme_handle = (uintptr_t)t;
    if (t) { strlcpy(t->app, w->theme_app, sizeof t->app); strlcpy(t->sub, w->theme_sub, sizeof t->sub); }
}
static ux_theme_t *ux_open_theme(HWND hwnd, const WCHAR *clslist, bool derive) {
    w32win_t *w = hwnd ? W((uintptr_t)hwnd) : NULL;
    if (!ux_enabled || !theme_visual_styles_active()) return NULL;
    if (!(ux_app_props & 2)) return NULL;                       /* STAP_ALLOW_CONTROLS */
    if (w && w->theme_disabled) return NULL;
    char first[48] = "";
    if (clslist) {
        char a[192] = "";
        um_w2a(clslist, a, sizeof a);
        char *s = a;
        while (*s) {
            char *semi = strchr(s, ';'); if (semi) *semi = 0;
            char n[48]; ux_upper(n, s, sizeof n);
            char *p = n; while (*p == ' ') p++;
            if (ux_class_supported(p)) { strlcpy(first, p, sizeof first); break; }
            if (!semi) break;
            s = semi + 1;
        }
    } else if (derive) {
        char n[48]; ux_upper(n, ux_class_ctl(w), sizeof n);
        if (ux_class_supported(n)) strlcpy(first, n, sizeof first);
    }
    if (!first[0]) return NULL;
    for (unsigned i = 0; i < ARRAY_LEN(ux_themes); i++) if (ux_themes[i].magic != UXT_MAGIC) {
        ux_theme_t *t = &ux_themes[i];
        memset(t, 0, sizeof *t);
        t->magic = UXT_MAGIC; strlcpy(t->cls, first, sizeof t->cls);
        t->hwnd = (uint64_t)(uintptr_t)hwnd; t->owner = P; t->gen = theme_generation;
        if (w) { strlcpy(t->app, w->theme_app, sizeof t->app); strlcpy(t->sub, w->theme_sub, sizeof t->sub); }
        return t;
    }
    return NULL;
}
static void *WINAPI OpenThemeData(HWND hwnd, const WCHAR *cls) { return ux_open_theme(hwnd, cls, true); }
static void *WINAPI OpenThemeDataForDpi(HWND hwnd, const WCHAR *cls, UINT dpi) { (void)dpi; return ux_open_theme(hwnd, cls, true); }
static void *WINAPI OpenThemeDataEx(HWND hwnd, const WCHAR *cls, DWORD flags) { (void)flags; return ux_open_theme(hwnd, cls, true); }
static LONG WINAPI CloseThemeData(void *h) {
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    w32win_t *w = t->hwnd ? W((uintptr_t)t->hwnd) : NULL;
    if (w && w->theme_handle == (uintptr_t)t) w->theme_handle = 0;
    t->magic = 0;
    return UX_OK;
}
static LONG WINAPI IsThemeActive(void) { return ux_enabled && theme_visual_styles_active() ? 1 : 0; }
static LONG WINAPI IsAppThemed(void) { return ux_enabled && theme_visual_styles_active() && (ux_app_props & 2) ? 1 : 0; }
static LONG WINAPI IsThemePartDefined(void *h, int part, int state) {
    ux_theme_t *t = UXT(h); if (!t) return 0;
    (void)state;
    if (!strcmp(t->cls, "BUTTON")) return part >= 1 && part <= 11;
    if (!strcmp(t->cls, "EDIT")) return part >= 1 && part <= 9;
    if (!strcmp(t->cls, "COMBOBOX")) return part >= 1 && part <= 9;
    if (!strcmp(t->cls, "SCROLLBAR")) return part >= 1 && part <= 11;
    if (!strcmp(t->cls, "TAB")) return part >= 1 && part <= 11;
    if (!strcmp(t->cls, "HEADER")) return part >= 1 && part <= 7;
    if (!strcmp(t->cls, "PROGRESS")) return part >= 1 && part <= 12;
    if (!strcmp(t->cls, "TRACKBAR")) return part >= 1 && part <= 12;
    if (!strcmp(t->cls, "LISTVIEW")) return part >= 1 && part <= 10;
    if (!strcmp(t->cls, "TOOLBAR")) return part >= 1 && part <= 8;
    if (!strcmp(t->cls, "TOOLTIP")) return part >= 1 && part <= 7;
    if (!strcmp(t->cls, "STATUS")) return part >= 1 && part <= 3;
    if (!strcmp(t->cls, "MENU")) return part >= 1 && part <= 20;
    if (!strcmp(t->cls, "WINDOW")) return part >= 1 && part <= 39;
    if (!strcmp(t->cls, "TREEVIEW")) return part >= 1 && part <= 9;
    return 0;
}
static LONG WINAPI SetWindowTheme(HWND hwnd, const WCHAR *app, const WCHAR *id) {
    w32win_t *w = W((uintptr_t)hwnd); if (!w) return UX_E_HANDLE;
    char a[48] = "", s[64] = "";
    if (app) um_w2a(app, a, sizeof a);
    if (id) um_w2a(id, s, sizeof s);
    strlcpy(w->theme_app, a, sizeof w->theme_app);
    strlcpy(w->theme_sub, s, sizeof w->theme_sub);
    bool disable = app && !a[0];
    w->theme_disabled = disable;
    ux_theme_t *old = UXT((void *)w->theme_handle);
    if (old) { old->magic = 0; w->theme_handle = 0; }
    if (!disable && ux_enabled && theme_visual_styles_active() && (ux_app_props & 2)) {
        ux_theme_t *t = ux_open_theme(hwnd, NULL, true);
        if (t) ux_theme_attach(w, t);
    }
    if (w->ctl) draw_control(w);
    return UX_OK;
}
static void *WINAPI GetWindowTheme(HWND hwnd) {
    w32win_t *w = W((uintptr_t)hwnd); if (!w) return NULL;
    ux_theme_t *t = UXT((void *)w->theme_handle);
    return t ? (void *)t : NULL;
}
static DWORD WINAPI GetThemeAppProperties(void) { return ux_app_props; }
static void WINAPI SetThemeAppProperties(DWORD f) { ux_app_props = f & 7; }
static LONG WINAPI EnableThemeDialogTexture(HWND hwnd, DWORD f) {
    w32win_t *w = W((uintptr_t)hwnd); if (!w) return UX_E_HANDLE;
    w->theme_dialog_texture = (f & 2) != 0;
    return UX_OK;
}
static LONG WINAPI IsThemeDialogTextureEnabled(HWND hwnd) { w32win_t *w = W((uintptr_t)hwnd); return w && w->theme_dialog_texture; }
static LONG WINAPI GetCurrentThemeName(WCHAR *a, int an, WCHAR *b, int bn, WCHAR *c, int cn) {
    if (!ux_enabled || !theme_visual_styles_active()) return UX_E_PROPNOTSUPPORTED;
    char path[96]; snprintf(path, sizeof path, "C:\\WRLD\\Resources\\Themes\\%s.wrldstyle", style_file(theme_id));
    if (a && an > 0) um_a2w(path, a, an);
    if (b && bn > 0) um_a2w("NormalColor", b, bn);
    if (c && cn > 0) um_a2w("NormalSize", c, cn);
    return UX_OK;
}
static LONG WINAPI EnableTheming(BOOL f) { ux_enabled = f != 0; return UX_OK; }

/* ---------------- theme colours / metrics ---------------- */
static COLORREF ux_cr(uint32_t c) { return (COLORREF)(((c >> 16) & 0xFF) | (c & 0xFF00) | ((c & 0xFF) << 16)); }
static bool ux_part_colors(ux_theme_t *t, int part, int state, int prop, COLORREF *out) {
    bool dis = state == 4 || (state >= 4 && state <= 4 && !strcmp(t->cls, "TAB"));
    uint32_t text = dis ? T.gray_text : T.text, fill = T.face, border = T.face_dark, glow = T.title_hi ? T.title_hi : T.title_top;
    if (!strcmp(t->cls, "WINDOW")) {
        if (part >= 1 && part <= 6) { fill = (state == 1 || state == 0) ? T.title_top : T.ititle_top; text = (state == 1 || state == 0) ? T.title_text : T.ititle_text; border = T.frame_out; glow = T.title_hi; }
        else if (part >= 7 && part <= 12) { fill = T.frame_mid; border = T.frame_out; }
        else if (part == 18 || part == 19 || part == 20) { fill = T.close_top ? T.close_top : T.close_bot; border = T.frame_out; text = WHITE; }
        else if (part >= 15 && part <= 24) { fill = T.cap_top ? T.cap_top : T.face_light; border = T.frame_out; text = T.cap_glyph ? T.cap_glyph : T.title_text; }
        else { fill = T.face; text = T.text; }
    } else if (!strcmp(t->cls, "BUTTON")) {
        fill = T.face; border = T.btn_border; text = T.text;
        if (state == 2) { fill = T.btn_hot_a; border = T.btn_hot_b; }
        else if (state == 3) { fill = T.btn_bot; }
    } else if (!strcmp(t->cls, "EDIT")) {
        fill = dis ? T.face : T.window_bg; border = T.face_dark; text = dis ? T.gray_text : T.text;
    } else if (!strcmp(t->cls, "COMBOBOX")) {
        fill = (part == 1 || part == 6 || part == 7) ? T.face : T.window_bg; border = T.face_dark;
    } else if (!strcmp(t->cls, "LISTVIEW") || !strcmp(t->cls, "TREEVIEW")) {
        fill = (part == 1 && state == 3) ? T.select : T.window_bg;
        text = (part == 1 && state == 3) ? T.select_text : T.text;
        border = T.face_dark;
    } else if (!strcmp(t->cls, "MENU")) {
        fill = T.menu_bg; border = T.menu_border; text = T.text;
        if ((part == 14 || part == 8) && (state == 2 || state == 3)) { fill = T.menu_border; text = T.select_text; }
    } else if (!strcmp(t->cls, "TOOLTIP")) {
        fill = dark_mode ? T.face : 0xFFFFE1; border = T.menu_border; text = dark_mode ? T.text : BLACK;
    } else if (!strcmp(t->cls, "TAB")) {
        fill = (part == 1 && state == 3) ? T.face : T.face_dark; border = T.face_dark;
    } else if (!strcmp(t->cls, "PROGRESS")) {
        fill = (part == 3 || part == 4 || part == 5 || part == 6) ? T.select : T.window_bg; border = T.face_dark;
    }
    switch (prop) {
    case 3801: *out = ux_cr(border); return true;      /* TMT_BORDERCOLOR */
    case 3802: *out = ux_cr(fill); return true;        /* TMT_FILLCOLOR */
    case 3803: *out = ux_cr(text); return true;        /* TMT_TEXTCOLOR */
    case 3808: *out = ux_cr(fill); return true;        /* TMT_EDGEFILLCOLOR */
    case 3809: *out = 0; return true;                  /* TMT_TRANSPARENTCOLOR */
    case 3816: *out = ux_cr(glow); return true;        /* TMT_GLOWCOLOR */
    case 3821: case 3822: case 3824: *out = ux_cr(prop == 3822 ? border : prop == 3824 ? text : fill); return true;
    }
    return false;
}
static LONG WINAPI GetThemeColor(void *h, int part, int state, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    COLORREF c;
    if (!ux_part_colors(t, part, state, id, &c)) return UX_E_PROPNOTSUPPORTED;
    *(COLORREF *)out = c;
    return UX_OK;
}
static LONG WINAPI GetThemeInt(void *h, int part, int state, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE; (void)part; (void)state;
    switch (id) {
    case 1301: *(int *)out = 32; return UX_OK;         /* MINCOLORDEPTH */
    case 2403: *(int *)out = T.classic ? 1 : 2; return UX_OK;   /* BORDERSIZE */
    case 2416: *(int *)out = GetSystemMetrics(2); return UX_OK; /* WIDTH */
    case 2417: *(int *)out = GetSystemMetrics(20); return UX_OK;/* HEIGHT */
    }
    return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI GetThemeBool(void *h, int part, int state, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE; (void)part; (void)state;
    if (id == 1001) { *(BOOL *)out = !theme_visual_styles_active(); return UX_OK; }   /* FLATMENUS */
    if (id == 2201) { *(BOOL *)out = 0; return UX_OK; }                               /* TRANSPARENT */
    return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI GetThemeEnumValue(void *h, int part, int state, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE; (void)part;
    if (id == 4008 || id == 4010 || id == 4011 || id == 4012) { *(int *)out = state ? state : 1; return UX_OK; }
    return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI GetThemePosition(void *h, int part, int state, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE; (void)part; (void)state;
    if (id == 3401 || id == 3402 || id == 3403) { ((LONG *)out)[0] = 0; ((LONG *)out)[1] = 0; return UX_OK; }   /* OFFSET/ALIGN */
    return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI GetThemeRect(void *h, int part, int state, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE; (void)part; (void)state;
    if (id == 5002) { LONG *r = out; r[0] = 0; r[1] = 0; r[2] = 100; r[3] = 30; return UX_OK; }   /* DEFAULTPANESIZE */
    return UX_E_PROPNOTSUPPORTED;
}
static void ux_margins(ux_theme_t *t, int part, int id, int *m) {
    m[0] = m[1] = m[2] = m[3] = 0;
    if (id == 3603) { m[0] = 8; m[1] = 8; m[2] = 4; m[3] = 4; return; }        /* CAPTIONMARGINS */
    int b = 2;
    if (!strcmp(t->cls, "WINDOW") && part >= 1 && part <= 6) b = 0;
    if (!strcmp(t->cls, "EDIT")) b = 2;
    if (b) { m[0] = b; m[1] = b; m[2] = b; m[3] = b; }
}
static LONG WINAPI GetThemeMargins(void *h, void *dc, int part, int state, int id, void *rc, void *out) {
    (void)dc; (void)rc;
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE; (void)state;
    if (id != 205 && id != 3601 && id != 3602 && id != 3603) return UX_E_PROPNOTSUPPORTED;
    ux_margins(t, part, id, (int *)out);
    return UX_OK;
}
static void ux_logfont(void *dst, bool wide, int font, int weight) {
    uint8_t *b = dst;
    memset(b, 0, wide ? 92 : 60);
    *(LONG *)(b + 0) = -font_height(font);
    *(LONG *)(b + 4) = 0;
    *(LONG *)(b + 16) = weight;
    b[20] = 0; b[21] = 0; b[22] = 0; b[23] = 1; b[24] = 0; b[27] = 0x22;
    if (wide) um_a2w("Tahoma", (WCHAR *)(b + 28), 32); else strlcpy((char *)(b + 28), "Tahoma", 32);
}
static LONG WINAPI GetThemeFont(void *h, void *dc, int part, int state, int id, void *out) {
    (void)dc; (void)state;
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    if (id != 210) return UX_E_PROPNOTSUPPORTED;       /* TMT_FONT */
    int font = (!strcmp(t->cls, "WINDOW") && part >= 1 && part <= 6) ? FONT_UI_BOLD : FONT_UI;
    ux_logfont(out, true, font, font == FONT_UI_BOLD ? 700 : 400);
    return UX_OK;
}
static LONG WINAPI GetThemeTextExtent(void *h, void *dc, int part, int state, const WCHAR *text, int count, DWORD flags, const void *bound, void *out) {
    (void)part; (void)state;
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    if (!text) { memset(out, 0, 16); return UX_E_INVALIDARG; }
    char a[2048]; int n = count < 0 ? 0 : count;
    if (count < 0) { int k = 0; while (text[k] && k < 2047) k++; n = k; }
    if (n > 2047) n = 2047;
    WCHAR tmp[2048]; memcpy(tmp, text, (size_t)n * 2); tmp[n] = 0; w2u(tmp, a, sizeof a);
    dc_t *d = DC((uintptr_t)dc); int f = d ? dcfont(d) : FONT_UI;
    LONG tw = text_width(f, a), th = font_height(f);
    LONG *o = out;
    if (bound) {
        const LONG *r = bound; o[0] = r[0]; o[1] = r[1]; o[2] = r[2]; o[3] = r[3];
        if (flags & 1) { int cw = (r[2] - r[0]); if (tw < cw) o[0] = r[0] + (cw - tw) / 2; o[2] = o[0] + MIN(tw, cw); }
        else { if (tw > r[2] - r[0]) tw = r[2] - r[0]; o[2] = r[0] + tw; }
        if (flags & 4) { int chh = r[3] - r[1]; if (th < chh) o[1] = r[1] + (chh - th) / 2; o[3] = o[1] + MIN(th, chh); }
        else { if (th > r[3] - r[1]) th = r[3] - r[1]; o[3] = r[1] + th; }
    } else { o[0] = o[1] = 0; o[2] = tw; o[3] = th; }
    return UX_OK;
}
static LONG WINAPI GetThemeTextMetrics(void *h, void *dc, int part, int state, void *out) {
    (void)part; (void)state;
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    dc_t *d = DC((uintptr_t)dc); int f = d ? dcfont(d) : FONT_UI;
    uint8_t *b = out; memset(b, 0, 60);
    *(LONG *)(b + 0) = font_height(f); *(LONG *)(b + 4) = font_ascent(f); *(LONG *)(b + 8) = font_height(f) - font_ascent(f);
    *(LONG *)(b + 20) = text_width(f, "x"); *(LONG *)(b + 24) = text_width(f, "W"); *(LONG *)(b + 28) = 400;
    *(LONG *)(b + 36) = 96; *(LONG *)(b + 40) = 96;
    *(WCHAR *)(b + 44) = 32; *(WCHAR *)(b + 46) = 0xFFFC; *(WCHAR *)(b + 48) = '?'; *(WCHAR *)(b + 50) = ' ';
    b[52] = 0; b[53] = 0; b[54] = 0; b[55] = f == FONT_MONO ? 0x30 : 0x26; b[56] = 1;
    return UX_OK;
}
static LONG WINAPI GetThemeBackgroundContentRect(void *h, void *dc, int part, int state, const void *rc, void *out) {
    (void)dc; (void)state;
    if (!rc || !out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    const LONG *r = rc; LONG *o = out; memcpy(o, r, 16);
    int m[4]; ux_margins(t, part, 3602, m);
    o[0] += m[0]; o[1] += m[2]; o[2] -= m[1]; o[3] -= m[3];
    if (o[2] < o[0]) o[2] = o[0]; if (o[3] < o[1]) o[3] = o[1];
    return UX_OK;
}
static LONG WINAPI GetThemeBackgroundExtent(void *h, void *dc, int part, int state, const void *rc, void *out) {
    (void)dc; (void)state;
    if (!rc || !out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    const LONG *r = rc; LONG *o = out; memcpy(o, r, 16);
    int m[4]; ux_margins(t, part, 3602, m);
    o[0] -= m[0]; o[1] -= m[2]; o[2] += m[1]; o[3] += m[3];
    return UX_OK;
}
static LONG WINAPI GetThemeBackgroundRegion(void *h, void *dc, int part, int state, const void *rc, void **out) {
    (void)dc; (void)state;
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    if (!rc) { *out = NULL; return UX_E_INVALIDARG; }
    const LONG *r = rc;
    if (r[2] <= r[0] || r[3] <= r[1]) { *out = NULL; return UX_S_FALSE; }
    *out = (void *)CreateRectRgn(r[0], r[1], r[2], r[3]);
    return UX_OK;
}
static LONG WINAPI GetThemeBitmap(void *h, int part, int state, int id, DWORD flags, void **out) {
    (void)part; (void)state; (void)id; (void)flags;
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    *out = NULL;
    return UX_E_NOTIMPL;                                /* no bitmap stream: caller draws vector parts */
}
static LONG WINAPI HitTestThemeBackground(void *h, void *dc, int part, int state, DWORD flags, const void *rc, void *rgn, POINT32 pt, void *out) {
    (void)dc; (void)state; (void)flags; (void)rgn;
    if (!rc || !out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE; (void)part;
    const LONG *r = rc;
    *(WORD *)out = (pt.x >= r[0] && pt.x < r[2] && pt.y >= r[1] && pt.y < r[3]) ? 1 : 0;   /* HTCLIENT / HTNOWHERE */
    return UX_OK;
}
static DWORD WINAPI GetThemeSysColor(void *h, int id) {
    if (!UXT(h) && h) return 0;
    if (id < 0 || id > 30) return 0;
    return GetSysColor(id);
}
static void *WINAPI GetThemeSysColorBrush(void *h, int id) {
    if (!UXT(h) && h) return NULL;
    if (id < 0 || id > 30) return NULL;
    return (void *)GetSysColorBrush(id);
}
static LONG WINAPI GetThemeSysFont(void *h, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    if (!UXT(h) && h) return UX_E_HANDLE;
    if (id < 800 || id > 820) return UX_E_PROPNOTSUPPORTED;
    int font = (id == 801 || id == 802) ? FONT_UI_BOLD : FONT_UI;
    ux_logfont(out, true, font, font == FONT_UI_BOLD ? 700 : 400);
    return UX_OK;
}
static LONG WINAPI GetThemeSysSize(void *h, int id) {
    if (!UXT(h) && h) return 0;
    if (id < 0 || id > 100) return 0;
    return GetSystemMetrics(id);
}
static LONG WINAPI GetThemeSysBool(void *h, int id) {
    if (!UXT(h) && h) return 0;
    if (id == 1001) return !theme_visual_styles_active();
    return 0;
}
static LONG WINAPI GetThemeSysString(void *h, int id, WCHAR *out, int c) {
    if (!out || c <= 0) return UX_E_INVALIDARG;
    if (!UXT(h)) return UX_E_HANDLE;
    (void)id; *out = 0; return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI GetThemeSysInt(void *h, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    if (!UXT(h)) return UX_E_HANDLE;
    if (id == 2400 || id == 2401) { *(int *)out = 96; return UX_OK; }    /* DPIX / DPIY */
    if (id == 1301) { *(int *)out = 32; return UX_OK; }
    return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI IsThemeBackgroundPartiallyTransparent(void *h, int part, int state) {
    ux_theme_t *t = UXT(h); if (!t) return 0;
    (void)part; (void)state;
    return 0;                                           /* painted parts are opaque */
}
static LONG WINAPI GetThemeMetric(void *h, void *dc, int part, int state, int id, void *out) {
    (void)dc; (void)state;
    if (!out) return UX_E_INVALIDARG;
    int v = 0;
    LONG r = GetThemeInt(h, part, 0, id, &v);
    if (r == UX_OK) { *(int *)out = v; return UX_OK; }
    return r;
}
static LONG WINAPI GetThemeString(void *h, int part, int state, int id, WCHAR *out, int c) {
    if (!out || c <= 0) return UX_E_INVALIDARG;
    if (!UXT(h)) return UX_E_HANDLE;
    (void)part; (void)state; (void)id; *out = 0; return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI GetThemeIntList(void *h, int part, int state, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    if (!UXT(h)) return UX_E_HANDLE;
    (void)part; (void)state; (void)id; memset(out, 0, 8); return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI GetThemePropertyOrigin(void *h, int part, int state, int id, void *out) {
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    COLORREF c; int v; BOOL b;
    if (id == 205 || id == 3601 || id == 3602 || id == 3603 || id == 210 || id == 2201 || id == 1001 || id == 1301 ||
        id == 2403 || id == 2416 || id == 2417 || id == 3401 || id == 3402 || id == 3403 || id == 5002 ||
        (id >= 4008 && id <= 4012) || ux_part_colors(t, part, state, id, &c)) {
        (void)v; (void)b; *(int *)out = 3;              /* PO_GLOBAL */
    } else *(int *)out = 4;                             /* PO_NOTFOUND */
    return UX_OK;
}
static LONG WINAPI GetThemeFilename(void *h, int part, int state, int id, WCHAR *out, int c) {
    if (!out || c <= 0) return UX_E_INVALIDARG;
    if (!UXT(h)) return UX_E_HANDLE;
    (void)part; (void)state; (void)id; *out = 0; return UX_E_PROPNOTSUPPORTED;
}
static LONG WINAPI GetThemeDocumentationProperty(const WCHAR *name, const WCHAR *prop, WCHAR *out, int c) {
    (void)name; (void)prop;
    if (!out || c <= 0) return UX_E_INVALIDARG;
    *out = 0;
    return UX_E_PROPNOTSUPPORTED;
}

/* ---------------- themed drawing ---------------- */
static void ux_draw_bg(ux_theme_t *t, dc_t *d, int part, int state, const RECT32 *rc) {
    rect_t r = R(d->ox + rc->l, d->oy + rc->t, rc->r - rc->l, rc->b - rc->t);
    canvas_t *s = d->surf;
    bool dis = state == 4 || (state == 7 && !strcmp(t->cls, "BUTTON"));
    if (!strcmp(t->cls, "BUTTON")) {
        if (part == 3) {                                     /* checkbox */
            bool checked = state >= 5 && state <= 12;
            fill_rect(s, r.x, r.y, r.w, r.h, T.face);
            draw_check(s, r.x, r.y + (r.h - 13) / 2, checked, state == 2 || state == 6);
            if (state >= 9 && state <= 12) fill_rect(s, r.x + 3, r.y + r.h / 2 - 1, 7, 2, T.text);
        } else if (part == 2) {                              /* radio */
            fill_rect(s, r.x, r.y, r.w, r.h, T.face);
            draw_radio(s, r.x, r.y + (r.h - 13) / 2, state >= 5 && state <= 8, state == 2 || state == 6);
        } else if (part == 4) {
            draw_group(s, r, "");
        } else {
            bool hot = state == 2, press = state == 3, focus = state == 5;
            draw_button(s, r, "", hot, press, focus, !dis);
        }
    } else if (!strcmp(t->cls, "EDIT")) {
        fill_rect(s, r.x, r.y, r.w, r.h, T.face);
        draw_sunken_box(s, r, (state == 4 || state == 6) ? T.face : T.window_bg);
    } else if (!strcmp(t->cls, "COMBOBOX")) {
        if (part == 1 || part == 6 || part == 7) {
            fill_rect(s, r.x, r.y, r.w, r.h, T.face);
            draw_button(s, r, "", state == 2, state == 3, false, state != 4);
            draw_arrow(s, r.x + r.w / 2, r.y + r.h / 2 - 1, 1, T.text);
        } else { fill_rect(s, r.x, r.y, r.w, r.h, part == 5 ? T.face : T.window_bg); draw_rect(s, r.x, r.y, r.w, r.h, T.face_dark); }
    } else if (!strcmp(t->cls, "SCROLLBAR")) {
        if (part == 1) {
            fill_rect(s, r.x, r.y, r.w, r.h, state == 2 ? T.btn_hot_a : T.btn_top ? T.btn_top : T.face_dark);
            draw_rect(s, r.x, r.y, r.w, r.h, T.sb_border ? T.sb_border : T.face_dark);
        } else if (part == 2 || part == 3 || part == 8 || part == 9) {
            fill_rect(s, r.x, r.y, r.w, r.h, T.face);
            gradient_v(s, r.x + 1, r.y + 1, MAX(0, r.w - 2), MAX(0, r.h - 2), T.sb_thumb_top, T.sb_thumb_bot);
        } else { fill_rect(s, r.x, r.y, r.w, r.h, T.sb_track ? T.sb_track : T.face); }
    } else if (!strcmp(t->cls, "TAB")) {
        if (part >= 1 && part <= 8) draw_tab(s, r, "", state == 3 || state == 5, state == 2);
        else { fill_rect(s, r.x, r.y, r.w, r.h, T.face); draw_rect(s, r.x, r.y, r.w, r.h, T.face_dark); }
    } else if (!strcmp(t->cls, "HEADER")) {
        fill_rect(s, r.x, r.y, r.w, r.h, state == 2 ? T.face_light : state == 3 ? T.face_dark : T.face);
        bevel_deep(s, r.x, r.y, r.w, r.h, state != 3);
    } else if (!strcmp(t->cls, "PROGRESS")) {
        if (part == 1 || part == 2 || part == 11 || part == 12) draw_sunken_box(s, r, T.window_bg);
        else { fill_rect(s, r.x + 2, r.y + 2, MAX(0, r.w - 4), MAX(0, r.h - 4), T.select ? T.select : T.check); }
    } else if (!strcmp(t->cls, "TRACKBAR")) {
        if (part == 1 || part == 2) bevel_deep(s, r.x, r.y, r.w, r.h, false);
        else if (part >= 3 && part <= 6) { fill_rect(s, r.x, r.y, r.w, r.h, T.face); bevel_deep(s, r.x, r.y, r.w, r.h, true); }
        else fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    } else if (!strcmp(t->cls, "LISTVIEW") || !strcmp(t->cls, "TREEVIEW")) {
        if (part == 1 && state == 3) fill_rect(s, r.x, r.y, r.w, r.h, T.select);
        else if (part == 1 && state == 2) fill_rect(s, r.x, r.y, r.w, r.h, T.hot ? T.hot : T.face_light);
        else fill_rect(s, r.x, r.y, r.w, r.h, T.window_bg);
    } else if (!strcmp(t->cls, "TOOLBAR")) {
        if (part >= 1 && part <= 4) draw_button(s, r, "", state == 2, state == 3, state == 5, state != 4);
        else if (part == 5 || part == 6) fill_rect(s, r.x, r.y, MAX(1, r.w), MAX(1, r.h), T.face_dark);
        else fill_rect(s, r.x, r.y, r.w, r.h, T.face);
    } else if (!strcmp(t->cls, "TOOLTIP")) {
        uint32_t bg = dark_mode ? T.face : HEX(0xFFFFE1), fg = dark_mode ? T.menu_border : BLACK;
        fill_rect(s, r.x, r.y, r.w, r.h, fg); fill_rect(s, r.x + 1, r.y + 1, MAX(0, r.w - 2), MAX(0, r.h - 2), bg);
    } else if (!strcmp(t->cls, "STATUS")) {
        fill_rect(s, r.x, r.y, r.w, r.h, T.face);
        hline(s, r.x, r.y, r.w, T.face_light); hline(s, r.x, r.y + r.h - 1, r.w, T.face_dark);
        if (part == 1) vline(s, r.x + r.w - 1, r.y + 1, MAX(0, r.h - 2), T.face_dark);
    } else if (!strcmp(t->cls, "MENU")) {
        if (part == 7 || part == 9 || part == 10 || part == 13) { fill_rect(s, r.x, r.y, r.w, r.h, T.menu_bg); draw_rect(s, r.x, r.y, r.w, r.h, T.menu_border); }
        else if (part == 8 || part == 14) { if (state == 2 || state == 3) fill_rect(s, r.x, r.y, r.w, r.h, T.hot ? T.hot : T.menu_border); else fill_rect(s, r.x, r.y, r.w, r.h, T.menu_bg); }
        else if (part == 15) fill_rect(s, r.x, r.y + r.h / 2, r.w, 1, T.menu_border);
        else fill_rect(s, r.x, r.y, r.w, r.h, T.menu_bg);
    } else if (!strcmp(t->cls, "WINDOW")) {
        if (part >= 1 && part <= 6) {                       /* caption */
            uint32_t a = (state == 1 || state == 0) ? T.title_top : T.ititle_top;
            uint32_t b = (state == 1 || state == 0) ? (T.title_bot ? T.title_bot : T.title_top) : (T.ititle_bot ? T.ititle_bot : T.ititle_top);
            gradient_v(s, r.x, r.y, r.w, r.h, a, b);
            hline(s, r.x, r.y, r.w, T.frame_out);
        } else if (part >= 7 && part <= 12) {               /* frame */
            fill_rect(s, r.x, r.y, r.w, r.h, (state == 1 || state == 0) ? T.frame_mid : T.iframe_mid);
            draw_rect(s, r.x, r.y, r.w, r.h, (state == 1 || state == 0) ? T.frame_out : T.iframe_out);
        } else if (part == 18 || part == 19 || part == 20) { /* close */
            fill_rect(s, r.x, r.y, r.w, r.h, state == 2 ? lighten(T.close_top ? T.close_top : T.close_bot, 50) : T.close_bot ? T.close_bot : HEX(0xA32A1C));
            uint32_t g = T.cap_glyph ? T.cap_glyph : WHITE;
            for (int i = 0; i < MIN(r.w, r.h) / 3; i++) { fill_rect(s, r.x + r.w / 2 - 4 + i, r.y + r.h / 2 - 4 + i, 2, 2, g); fill_rect(s, r.x + r.w / 2 + 3 - i, r.y + r.h / 2 - 4 + i, 2, 2, g); }
        } else if (part >= 15 && part <= 24) {              /* min/max/restore/help/system */
            fill_rect(s, r.x, r.y, r.w, r.h, state == 2 ? lighten(T.cap_top ? T.cap_top : T.face_light, 50) : (T.cap_top ? T.cap_top : T.face_light));
            draw_rect(s, r.x, r.y, r.w, r.h, T.cap_border ? T.cap_border : T.frame_out);
            uint32_t g = T.cap_glyph ? T.cap_glyph : T.title_text;
            if (part == 15 || part == 16) fill_rect(s, r.x + r.w / 2 - 4, r.y + r.h / 2 + 2, 9, 2, g);
            else if (part == 17) { draw_rect(s, r.x + r.w / 2 - 4, r.y + r.h / 2 - 4, 9, 9, g); fill_rect(s, r.x + r.w / 2 - 4, r.y + r.h / 2 - 4, 9, 2, g); }
            else if (part == 21) { draw_rect(s, r.x + r.w / 2 - 1, r.y + r.h / 2 - 5, 6, 6, g); draw_rect(s, r.x + r.w / 2 - 5, r.y + r.h / 2 - 1, 6, 6, g); }
            else fill_rect(s, r.x + r.w / 2 - 3, r.y + r.h / 2 - 3, 7, 7, g);
        } else { fill_rect(s, r.x, r.y, r.w, r.h, T.face); if (part == 29) draw_rect(s, r.x, r.y, r.w, r.h, T.frame_out); }
    } else { fill_rect(s, r.x, r.y, r.w, r.h, T.face); }
}
static LONG WINAPI DrawThemeBackground(void *h, void *hdc, int part, int state, const void *rc, const void *clip) {
    ux_theme_t *t = UXT(h); dc_t *d = DC((uintptr_t)hdc);
    if (!t) return UX_E_HANDLE;
    if (!d || !rc) return UX_E_INVALIDARG;
    if (!IsThemePartDefined(h, part, state)) return UX_E_NOTIMPL;
    rect_t sv; dc_begin(d, &sv);
    if (clip) { const LONG *c = clip; d->surf->clip = rect_intersect(d->surf->clip, R(d->ox + c[0], d->oy + c[1], c[2] - c[0], c[3] - c[1])); }
    ux_draw_bg(t, d, part, state, (const RECT32 *)rc);
    dc_end(d, sv);
    return UX_OK;
}
static LONG WINAPI DrawThemeBackgroundEx(void *h, void *hdc, int part, int state, const void *rc, const void *opts) {
    RECT32 cliprc; const void *clip = NULL;
    if (opts) {
        const uint8_t *o = opts; DWORD cb = *(const DWORD *)o, fl = *(const DWORD *)(o + 4);
        if (cb >= 24 && (fl & 1)) { memcpy(&cliprc, o + 8, 16); clip = &cliprc; }   /* DTBG_CLIPRECT */
    }
    return DrawThemeBackground(h, hdc, part, state, rc, clip);
}
static LONG WINAPI DrawThemeText(void *h, void *hdc, int part, int state, const WCHAR *text, int count, DWORD f1, DWORD f2, const void *rc) {
    (void)f2;
    ux_theme_t *t = UXT(h); dc_t *d = DC((uintptr_t)hdc);
    if (!t) return UX_E_HANDLE;
    if (!d || !rc || !text) return UX_E_INVALIDARG;
    char a[2048]; int n = count < 0 ? 0 : count;
    if (count < 0) { int k = 0; while (text[k] && k < 2047) k++; n = k; }
    if (n > 2047) n = 2047;
    WCHAR tmp[2048]; memcpy(tmp, text, (size_t)n * 2); tmp[n] = 0; w2u(tmp, a, sizeof a);
    COLORREF c; if (!ux_part_colors(t, part, state, 3803, &c)) c = ux_cr(T.text);
    RECT32 r; memcpy(&r, rc, sizeof r);
    rect_t sv; dc_begin(d, &sv);
    uint32_t old = d->text; d->text = cref(c);
    int fh = font_height(dcfont(d));
    int fmt = 0x20;                                        /* DT_SINGLELINE */
    if (f1 & 1) fmt |= 1;                                  /* DT_CENTER */
    else if (f1 & 2) fmt |= 2;                             /* DT_RIGHT */
    if (f1 & 4) fmt |= 4;                                  /* DT_VCENTER */
    if (f1 & 8) fmt |= 8;                                  /* DT_BOTTOM */
    (void)fh;
    DrawTextA((HDC)d, a, -1, &r, fmt);
    d->text = old;
    dc_end(d, sv);
    return UX_OK;
}
static LONG WINAPI DrawThemeTextEx(void *h, void *hdc, int part, int state, const WCHAR *text, int count, DWORD flags, void *rc, const void *opts) {
    if (opts) {
        const uint8_t *o = opts; DWORD osz = *(const DWORD *)o, ofl = *(const DWORD *)(o + 4);
        if (ofl & 1) {          /* DTT_TEXTCOLOR */
            COLORREF c = *(const COLORREF *)(o + 8);
            dc_t *d = DC((uintptr_t)hdc);
            if (!d) return UX_E_INVALIDARG;
            char a[2048]; int n = count < 0 ? 0 : MIN(count, 2047);
            if (count < 0) { n = 0; while (text && text[n] && n < 2047) n++; }
            WCHAR tmp[2048]; memcpy(tmp, text, (size_t)n * 2); tmp[n] = 0; w2u(tmp, a, sizeof a);
            RECT32 r = *(RECT32 *)rc;
            if (ofl & 0x200) {                          /* DTT_CALCRECT */
                int f = dcfont(d); r.r = r.l + text_width(f, a); r.b = r.t + font_height(f);
                memcpy(rc, &r, sizeof r); return UX_OK;
            }
            rect_t sv; dc_begin(d, &sv);
            uint32_t old = d->text; d->text = cref(c);
            DrawTextA((HDC)d, a, -1, &r, 0x20 | ((flags & 1) ? 1 : (flags & 2) ? 2 : 0) | ((flags & 4) ? 4 : 0));
            d->text = old; dc_end(d, sv);
            (void)osz;
            return UX_OK;
        }
    }
    return DrawThemeText(h, hdc, part, state, text, count, flags, 0, rc);
}
static LONG WINAPI DrawThemeEdge(void *h, void *hdc, int part, int state, const void *rc, DWORD edge, DWORD flags, void *out) {
    ux_theme_t *t = UXT(h); dc_t *d = DC((uintptr_t)hdc);
    if (!t) return UX_E_HANDLE;
    if (!d || !rc) return UX_E_INVALIDARG;
    (void)part; (void)state;
    RECT32 r = *(const RECT32 *)rc;
    DrawEdge((HDC)d, &r, edge, flags);
    if (out) *(RECT32 *)out = r;
    return UX_OK;
}
static LONG WINAPI DrawThemeIcon(void *h, void *hdc, int part, int state, const void *rc, void *il, int idx) {
    ux_theme_t *t = UXT(h); dc_t *d = DC((uintptr_t)hdc);
    if (!t) return UX_E_HANDLE;
    if (!d || !rc || !IL(il)) return UX_E_INVALIDARG;
    (void)part; (void)state;
    const LONG *r = rc;
    ImageList_Draw((HANDLE)il, idx, (HDC)d, r[0], r[1], 0);
    return UX_OK;
}
static LONG WINAPI DrawThemeParentBackground(void *hwnd, void *hdc, void *rc) {
    w32win_t *w = W((uintptr_t)hwnd); dc_t *d = DC((uintptr_t)hdc);
    if (!w || !d) return UX_E_HANDLE;
    rect_t sv; dc_begin(d, &sv);
    if (rc) { const LONG *r = rc; fill_rect(d->surf, d->ox + r[0], d->oy + r[1], r[2] - r[0], r[3] - r[1], w->is_dialog ? T.face : T.window_bg); }
    else fill_rect(d->surf, 0, 0, d->surf->w, d->surf->h, w->is_dialog ? T.face : T.window_bg);
    dc_end(d, sv);
    return UX_OK;
}
static LONG WINAPI DrawThemeParentBackgroundEx(void *hwnd, void *hdc, DWORD flags, void *rc) { (void)flags; return DrawThemeParentBackground(hwnd, hdc, rc); }
static LONG WINAPI GetThemePartSize(void *h, void *dc, int part, int state, const void *rc, int kind, void *out) {
    (void)state; (void)rc;
    if (!out) return UX_E_INVALIDARG;
    ux_theme_t *t = UXT(h); if (!t) return UX_E_HANDLE;
    LONG *sz = out;
    int hgt = font_height(FONT_UI) + 10;
    if (!strcmp(t->cls, "BUTTON")) {
        if (part == 3 || part == 2) { sz[0] = 13; sz[1] = 13; }
        else if (part == 4) { sz[0] = 100; sz[1] = hgt + 8; }
        else { sz[0] = 75; sz[1] = hgt; }
    } else if (!strcmp(t->cls, "EDIT")) { sz[0] = 100; sz[1] = hgt + 6; }
    else if (!strcmp(t->cls, "COMBOBOX")) { if (part == 1 || part == 6 || part == 7) { sz[0] = 17; sz[1] = hgt; } else { sz[0] = 100; sz[1] = hgt + 4; } }
    else if (!strcmp(t->cls, "SCROLLBAR")) { sz[0] = 17; sz[1] = 17; }
    else if (!strcmp(t->cls, "TAB")) { sz[0] = 60; sz[1] = hgt + 4; }
    else if (!strcmp(t->cls, "HEADER")) { sz[0] = 60; sz[1] = hgt; }
    else if (!strcmp(t->cls, "PROGRESS")) { sz[0] = 100; sz[1] = 20; }
    else if (!strcmp(t->cls, "TRACKBAR")) { sz[0] = 20; sz[1] = 20; }
    else if (!strcmp(t->cls, "TOOLBAR")) { sz[0] = 24; sz[1] = 24; }
    else if (!strcmp(t->cls, "TOOLTIP")) { sz[0] = 100; sz[1] = hgt + 8; }
    else if (!strcmp(t->cls, "STATUS")) { sz[0] = 100; sz[1] = hgt + 4; }
    else if (!strcmp(t->cls, "WINDOW")) {
        if (part >= 1 && part <= 6) { sz[0] = 100; sz[1] = T.title_h; }
        else if (part >= 18 && part <= 24) { sz[0] = T.cap_btn ? T.cap_btn : 18; sz[1] = T.cap_btn ? T.cap_btn : 18; }
        else { sz[0] = 100; sz[1] = T.border; }
    } else { sz[0] = 100; sz[1] = hgt; }
    (void)kind;
    return UX_OK;
}
static LONG WINAPI SetWindowThemeAttribute(HWND h, int attr, void *val, DWORD cb) {
    (void)attr; (void)val; (void)cb;
    if (!W((uintptr_t)h)) return (LONG)(int32_t)0x80070006u;
    return (LONG)UX_E_NOTIMPL;
}
static LONG WINAPI GetThemeStream(void *h, int part, int state, int id, void **out, DWORD *cb, void *inst) {
    (void)part; (void)state; (void)id; (void)inst;
    if (!UXT(h)) return UX_E_HANDLE;
    if (out) *out = NULL;
    if (cb) *cb = 0;
    return UX_E_NOTIMPL;
}

/* ---------------- Buffered paint (real off-screen paint buffers) ---------------- */
#define UXB_MAGIC 0x55584250u
typedef struct {
    uint32_t magic;
    HDC target, memdc, oldbmp;
    gdiobj_t *bmp;
    RECT32 rc;
    int fmt;
    DWORD flags;
    w32_proc_t *owner;
} ux_bp_t;
static ux_bp_t *UXB(void *h) {
    if (!h) return NULL;
    ux_bp_t *b = (ux_bp_t *)h;
    return b->magic == UXB_MAGIC ? b : NULL;
}
static LONG WINAPI BufferedPaintInit(void) { return UX_OK; }
static LONG WINAPI BufferedPaintUnInit(void) { return UX_OK; }
static void *WINAPI BeginBufferedPaint(void *hdcTarget, const void *prcTarget, int fmt, void *params, void **phdc) {
    if (phdc) *phdc = NULL;
    dc_t *td = DC((uintptr_t)hdcTarget);
    if (!td || !prcTarget || !phdc) return NULL;
    const RECT32 *r = prcTarget;
    int w = r->r - r->l, h = r->b - r->t;
    if (w <= 0 || h <= 0) return NULL;
    if (fmt < 0 || fmt > 3) return NULL;
    DWORD flags = 0;
    if (params) { const DWORD *p = params; if (p[0] >= 8) flags = p[1]; }
    ux_bp_t *b = kzalloc(sizeof *b);
    if (!b) return NULL;
    b->magic = UXB_MAGIC; b->target = (HDC)hdcTarget; b->rc = *r; b->fmt = fmt; b->flags = flags; b->owner = P;
    b->memdc = CreateCompatibleDC((HDC)hdcTarget);
    b->bmp = (gdiobj_t *)CreateCompatibleBitmap((HDC)hdcTarget, w, h);
    if (!b->memdc || !b->bmp) {
        if (b->memdc) DeleteDC(b->memdc);
        if (b->bmp) DeleteObject((HGDIOBJ)b->bmp);
        b->magic = 0; kfree(b); return NULL;
    }
    b->oldbmp = SelectObject(b->memdc, (HGDIOBJ)b->bmp);
    dc_t *md = DC((uintptr_t)b->memdc);
    if (md) { md->ox = md->oy = 0; md->clip = R(0, 0, w, h); }
    if (flags & 1) {                                    /* BPPF_ERASE */
        canvas_t *c = b->bmp->bmp;
        if (fmt == 2 || fmt == 3) memset(c->px, 0, (size_t)c->stride * c->h * 4);
        else fill_rect(c, 0, 0, w, h, T.window_bg);
    }
    *phdc = b->memdc;
    return b;
}
static LONG WINAPI EndBufferedPaint(void *hbp, BOOL update) {
    ux_bp_t *b = UXB(hbp); if (!b) return UX_E_HANDLE;
    if (update) {
        dc_t *td = DC((uintptr_t)b->target);
        if (td && b->bmp && b->bmp->bmp) {
            rect_t sv; dc_begin(td, &sv);
            blit(td->surf, td->ox + b->rc.l, td->oy + b->rc.t, b->bmp->bmp, 0, 0, b->bmp->bmp->w, b->bmp->bmp->h);
            dc_end(td, sv);
        }
    }
    if (b->memdc) {
        if (b->oldbmp) SelectObject(b->memdc, b->oldbmp);
        DeleteDC(b->memdc);
    }
    if (b->bmp) DeleteObject((HGDIOBJ)b->bmp);
    b->magic = 0; kfree(b);
    return UX_OK;
}
static LONG WINAPI BufferedPaintSetAlpha(void *hbp, const void *prc, BYTE alpha) {
    ux_bp_t *b = UXB(hbp); if (!b || !b->bmp || !b->bmp->bmp) return UX_E_INVALIDARG;
    canvas_t *c = b->bmp->bmp;
    int l = 0, t = 0, r = c->w, bt = c->h;
    if (prc) { const LONG *p = prc; l = CLAMP((int)p[0], 0, c->w); t = CLAMP((int)p[1], 0, c->h); r = CLAMP((int)p[2], 0, c->w); bt = CLAMP((int)p[3], 0, c->h); }
    for (int y = t; y < bt; y++) for (int x = l; x < r; x++) c->px[(size_t)y * c->stride + x] = (c->px[(size_t)y * c->stride + x] & 0xFFFFFFu) | ((uint32_t)alpha << 24);
    return UX_OK;
}
static LONG WINAPI BufferedPaintClear(void *hbp, const void *prc) {
    ux_bp_t *b = UXB(hbp); if (!b || !b->bmp || !b->bmp->bmp) return UX_E_INVALIDARG;
    canvas_t *c = b->bmp->bmp;
    int l = 0, t = 0, r = c->w, bt = c->h;
    if (prc) { const LONG *p = prc; l = CLAMP((int)p[0], 0, c->w); t = CLAMP((int)p[1], 0, c->h); r = CLAMP((int)p[2], 0, c->w); bt = CLAMP((int)p[3], 0, c->h); }
    for (int y = t; y < bt; y++) for (int x = l; x < r; x++) c->px[(size_t)y * c->stride + x] = 0;
    return UX_OK;
}
static LONG WINAPI BufferedPaintStopAllAnimations(HWND hwnd) { (void)hwnd; return UX_OK; }
static HDC WINAPI GetBufferedPaintDC(void *hbp) { ux_bp_t *b = UXB(hbp); return b ? b->memdc : NULL; }
static HDC WINAPI GetBufferedPaintTargetDC(void *hbp) { ux_bp_t *b = UXB(hbp); return b ? b->target : NULL; }
static LONG WINAPI GetBufferedPaintTargetRect(void *hbp, void *prc) {
    ux_bp_t *b = UXB(hbp); if (!b || !prc) return UX_E_INVALIDARG;
    memcpy(prc, &b->rc, sizeof b->rc); return UX_OK;
}
static LONG WINAPI GetBufferedPaintBits(void *hbp, void **ppb, int *pcx) {
    ux_bp_t *b = UXB(hbp);
    if (!b || !b->bmp || !b->bmp->bmp) return UX_E_INVALIDARG;
    if (ppb) *ppb = b->bmp->bmp->px;
    if (pcx) *pcx = b->bmp->bmp->stride;
    return UX_OK;
}

/* ---------------- shcore: DPI awareness/query ---------------- */
static LONG WINAPI GetDpiForMonitor(HANDLE mon, int type, UINT *dx, UINT *dy) {
    (void)type;
    if (!mon || (uintptr_t)mon != 0x4D4F4E31) return (LONG)0x80070006u;   /* E_HANDLE */
    if (dx) *dx = 96;
    if (dy) *dy = 96;
    return 0;
}
static LONG WINAPI GetScaleFactorForMonitor(HANDLE mon, int *scale) {
    if (!mon || (uintptr_t)mon != 0x4D4F4E31) return (LONG)0x80070006u;
    if (scale) *scale = 100;
    return 0;
}

#define UX(n) { "uxtheme", #n, (void *)n }
#define SH(n) { "shcore", #n, (void *)n }
#define SHL(n) { "shlwapi", #n, (void *)n }
const w32_api_t uxtheme_api[] = {
    UX(OpenThemeData), UX(OpenThemeDataEx), UX(OpenThemeDataForDpi), UX(CloseThemeData), UX(IsThemeActive), UX(IsAppThemed),
    UX(IsThemePartDefined), UX(SetWindowTheme), UX(GetWindowTheme), UX(GetThemeAppProperties), UX(SetThemeAppProperties),
    UX(EnableThemeDialogTexture), UX(IsThemeDialogTextureEnabled), UX(GetCurrentThemeName), UX(EnableTheming),
    UX(DrawThemeBackground), UX(DrawThemeBackgroundEx), UX(DrawThemeText), UX(DrawThemeTextEx), UX(DrawThemeEdge), UX(DrawThemeIcon),
    UX(DrawThemeParentBackground), UX(DrawThemeParentBackgroundEx),
    UX(GetThemeColor), UX(GetThemeInt), UX(GetThemeBool), UX(GetThemeEnumValue), UX(GetThemePosition), UX(GetThemeMargins),
    UX(GetThemePartSize), UX(GetThemeFont), UX(GetThemeTextExtent), UX(GetThemeTextMetrics), UX(GetThemeBackgroundContentRect),
    UX(GetThemeBackgroundExtent), UX(GetThemeBackgroundRegion), UX(GetThemeBitmap), UX(HitTestThemeBackground),
    UX(GetThemeSysColor), UX(GetThemeSysColorBrush), UX(GetThemeSysFont), UX(GetThemeSysSize), UX(GetThemeSysBool),
    UX(GetThemeSysString), UX(GetThemeSysInt),
    UX(IsThemeBackgroundPartiallyTransparent), UX(GetThemeMetric), UX(GetThemeString), UX(GetThemeRect), UX(GetThemeIntList),
    UX(GetThemePropertyOrigin), UX(GetThemeFilename), UX(GetThemeDocumentationProperty), UX(GetThemeStream), UX(SetWindowThemeAttribute),
    UX(BufferedPaintInit), UX(BufferedPaintUnInit), UX(BeginBufferedPaint), UX(EndBufferedPaint), UX(BufferedPaintSetAlpha),
    UX(BufferedPaintClear), UX(BufferedPaintStopAllAnimations), UX(GetBufferedPaintDC), UX(GetBufferedPaintTargetDC),
    UX(GetBufferedPaintTargetRect), UX(GetBufferedPaintBits),
    SH(GetDpiForMonitor), SH(GetScaleFactorForMonitor), SHL(GetDpiForMonitor), SHL(GetScaleFactorForMonitor),
    { NULL, NULL, NULL }
};
