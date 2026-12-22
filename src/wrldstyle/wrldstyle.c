/* .WRLDSTYLE file format parser, catalog, defaults, and file writer.
 *
 * This codebase owns the .wrldstyle INI format stored in STYLE_DIR. Runtime
 * widget drawing and colour overlays live in src/gui/theme.c; logon skins live
 * separately in src/wrldlogon/. */
#include "kernel.h"
#include "wrldstyle.h"
#include "fs.h"

extern uint32_t theme_generation;
extern int theme_id;

#define WRLDSTYLE_MAX 32

#define F(n, k, sh) { #n, offsetof(theme_t, n), k, sh }
static const wrldstyle_field_t style_fields[] = {
    F(title_h, 'i', 0), F(border, 'i', 0), F(cap_btn, 'i', 0), F(menubar_h, 'i', 0), F(taskbar_h, 'i', 0),
    F(glass_alpha, 'i', 0), F(iglass_alpha, 'i', 0), F(glass_blur, 'i', 0), F(glass, 'c', 1), F(iglass, 'c', 1),
    F(face, 'c', 0), F(face_dark, 'c', 0), F(face_light, 'c', 0), F(window_bg, 'c', 0), F(text, 'c', 0), F(gray_text, 'c', 0),
    F(select, 'c', 1), F(select_text, 'c', 0), F(hot, 'c', 1), F(hot_text, 'c', 0),
    F(title_hi, 'c', 1), F(title_top, 'c', 1), F(title_mid, 'c', 1), F(title_bot, 'c', 1),
    F(ititle_hi, 'c', 1), F(ititle_top, 'c', 1), F(ititle_mid, 'c', 1), F(ititle_bot, 'c', 1),
    F(title_text, 'c', 0), F(title_shadow, 'c', 1), F(ititle_text, 'c', 1),
    F(frame_out, 'c', 1), F(frame_mid, 'c', 1), F(frame_in, 'c', 1), F(iframe_out, 'c', 1), F(iframe_mid, 'c', 1), F(iframe_in, 'c', 1),
    F(cap_top, 'c', 1), F(cap_bot, 'c', 1), F(cap_border, 'c', 0), F(cap_glyph, 'c', 0), F(close_top, 'c', 0), F(close_bot, 'c', 0),
    F(tb_hi, 'c', 1), F(tb_top, 'c', 1), F(tb_mid, 'c', 1), F(tb_bot, 'c', 1), F(tb_text, 'c', 0),
    F(tray_hi, 'c', 1), F(tray_top, 'c', 1), F(tray_bot, 'c', 1), F(tray_border, 'c', 1), F(tray_text, 'c', 0),
    F(start_hi, 'c', 0), F(start_top, 'c', 0), F(start_bot, 'c', 0), F(start_text, 'c', 0), F(start_shadow, 'c', 0),
    F(tbtn_top, 'c', 1), F(tbtn_bot, 'c', 1), F(tbtn_border, 'c', 1), F(tbtn_act_top, 'c', 1), F(tbtn_act_bot, 'c', 1), F(tbtn_text, 'c', 0), F(tbtn_hot, 'c', 1),
    F(sm_head_top, 'c', 1), F(sm_head_bot, 'c', 1), F(sm_head_text, 'c', 0), F(sm_border, 'c', 1), F(sm_left, 'c', 0), F(sm_left_text, 'c', 0),
    F(sm_right, 'c', 1), F(sm_right_line, 'c', 1), F(sm_right_text, 'c', 0), F(sm_foot_top, 'c', 1), F(sm_foot_bot, 'c', 1), F(sm_accent, 'c', 0), F(sm_foot_text, 'c', 0),
    F(btn_border, 'c', 1), F(btn_top, 'c', 0), F(btn_bot, 'c', 0), F(btn_hot_a, 'c', 0), F(btn_hot_b, 'c', 0), F(btn_focus, 'c', 1),
    F(sb_track, 'c', 0), F(sb_thumb_top, 'c', 1), F(sb_thumb_bot, 'c', 1), F(sb_border, 'c', 1), F(check, 'c', 1),
    F(pane_top, 'c', 1), F(pane_bot, 'c', 1), F(pane_head_top, 'c', 0), F(pane_head_bot, 'c', 1), F(pane_head_text, 'c', 1), F(pane_body, 'c', 1), F(pane_link, 'c', 1),
    F(link, 'c', 0), F(link_head, 'c', 0), F(desktop_bg, 'c', 1), F(menu_bg, 'c', 0), F(menu_border, 'c', 0),
};
#undef F

typedef struct {
    char file[64], name[48], desc[160], wallpaper[24];
    theme_t base;
} style_entry_t;

static style_entry_t styles[WRLDSTYLE_MAX];
static int nstyles;

static const char *const builtin_files[THEME_BUILTIN] = {
    "Luna Blue", "Olive Green", "Silver", "WRLD Classic",
    "Aero", "Plex", "Vista Aero", "Royale", "Metro",
    "High Contrast Black", "High Contrast White",
    "High Contrast #1", "High Contrast #2", "Silver X"
};

/* Built-in fallback when .wrldstyle files are missing (e.g. safe mode recovery). */
static void make_classic_fallback(theme_t *t) {
    memset(t, 0, sizeof *t);
    t->classic = true; t->renderer = RENDER_CLASSIC;
    t->title_h = 22; t->border = 4; t->cap_btn = 16; t->menubar_h = 19; t->taskbar_h = 28;
    t->face = HEX(0xD4D0C8); t->face_dark = HEX(0x808080); t->face_light = WHITE;
    t->window_bg = WHITE; t->text = BLACK; t->gray_text = HEX(0x808080);
    t->title_top = HEX(0x0A246A); t->title_bot = HEX(0xA6CAF0);
    t->ititle_top = HEX(0x808080); t->ititle_bot = HEX(0xC0C0C0);
    t->title_text = WHITE; t->ititle_text = HEX(0xD4D0C8);
    t->select = HEX(0x0A246A); t->select_text = WHITE; t->hot = HEX(0x0A246A); t->hot_text = WHITE;
    t->tb_text = BLACK; t->tray_text = BLACK; t->tbtn_text = BLACK; t->start_text = BLACK;
    t->sm_head_top = HEX(0x000080); t->sm_head_bot = HEX(0x1084D0); t->sm_head_text = WHITE;
    t->sm_left = HEX(0xD4D0C8); t->sm_right = HEX(0xD4D0C8);
    t->pane_top = HEX(0xD4D0C8); t->pane_bot = HEX(0xD4D0C8); t->pane_head_top = HEX(0x0A246A); t->pane_head_bot = HEX(0x0A246A);
    t->pane_head_text = WHITE; t->pane_body = HEX(0xFFFFFF); t->pane_link = HEX(0x0000CC);
    t->link = HEX(0x0000CC); t->link_head = HEX(0x006000);
    t->desktop_bg = HEX(0x3A6EA5);
    t->menu_bg = HEX(0xD4D0C8); t->menu_border = HEX(0x808080);
    t->btn_focus = BLACK;
}

static uint32_t parse_color(const char *v) {
    while (*v == ' ') v++;
    if (!strncasecmp(v, "none", 4)) return 0;
    if (*v == '#') v++;
    uint32_t c = strtoul(v, NULL, 16);
    return strlen(v) > 6 && isxdigit((unsigned char)v[6]) ? c : (0xFF000000u | c);
}

static bool parse_bool(const char *v) {
    return *v == '1' || *v == 'y' || *v == 'Y' || *v == 't' || *v == 'T';
}

static bool parse_style(const char *file, theme_t *t, style_entry_t *meta, int depth) {
    char path[160];
    snprintf(path, sizeof path, STYLE_DIR "\\%s." STYLE_EXT, file);
    uint32_t len;
    char *txt = (char *)vfs_read_file(path, &len);
    if (!txt) return false;
    /* "Base=" is applied first, wherever it appears, so the file's own values win. */
    for (char *bl = txt; (bl = strstr(bl, "Base")); bl++) {
        if (bl != txt && bl[-1] != '\n') continue;
        char *q = bl + 4; while (*q == ' ') q++;
        if (*q != '=') continue;
        q++; while (*q == ' ') q++;
        char base[64]; int k = 0; while (*q && *q != '\r' && *q != '\n' && *q != ';' && k < 63) base[k++] = *q++;
        while (k && base[k - 1] == ' ') k--;
        base[k] = 0;
        if (depth < 4 && base[0] && strcasecmp(base, file)) parse_style(base, t, NULL, depth + 1);
        break;
    }
    for (char *line = txt; *line;) {
        char *e = line; while (*e && *e != '\n') e++;
        char save = *e; *e = 0;
        char *cr = strchr(line, '\r'); if (cr) *cr = 0;
        while (*line == ' ' || *line == '\t') line++;
        char *eq = strchr(line, '=');
        if (eq && *line != ';' && *line != '[') {
            *eq = 0; char *k = line, *v = eq + 1;
            for (char *q = eq - 1; q >= k && (*q == ' ' || *q == '\t'); q--) *q = 0;
            while (*v == ' ' || *v == '\t') v++;
            char *sc = strchr(v, ';'); if (sc && v[0] != '#') *sc = 0;
            if (!strcasecmp(k, "Base")) {}
            else if (!strcasecmp(k, "Name")) { if (meta) strlcpy(meta->name, v, sizeof meta->name); }
            else if (!strcasecmp(k, "Description")) { if (meta) strlcpy(meta->desc, v, sizeof meta->desc); }
            else if (!strcasecmp(k, "Wallpaper")) { if (meta) strlcpy(meta->wallpaper, v, sizeof meta->wallpaper); }
            else if (!strcasecmp(k, "HighContrast")) t->high_contrast = parse_bool(v);
            else if (!strcasecmp(k, "Renderer"))
                t->renderer = !strcasecmp(v, "classic") ? RENDER_CLASSIC : !strcasecmp(v, "aero") ? RENDER_AERO : !strcasecmp(v, "plex") ? RENDER_PLEX : !strcasecmp(v, "metro") ? RENDER_METRO : !strcasecmp(v, "silverx") ? RENDER_SILVERX : RENDER_LUNA;
            else for (unsigned i = 0; i < ARRAY_LEN(style_fields); i++) if (!strcasecmp(k, style_fields[i].name)) {
                if (style_fields[i].kind == 'i') *(int *)((uint8_t *)t + style_fields[i].off) = atoi(v);
                else *(uint32_t *)((uint8_t *)t + style_fields[i].off) = parse_color(v);
                break;
            }
        }
        *e = save; line = *e ? e + 1 : e;
    }
    kfree(txt);
    return true;
}

static void sanitize_style(theme_t *t) {
    t->classic = t->renderer == RENDER_CLASSIC;
    t->title_h = CLAMP(t->title_h, 16, 48); t->border = CLAMP(t->border, 1, 12); t->cap_btn = CLAMP(t->cap_btn, 12, t->title_h);
    t->menubar_h = CLAMP(t->menubar_h, 16, 30); t->taskbar_h = CLAMP(t->taskbar_h, 24, 48);
    t->glass_alpha = CLAMP(t->glass_alpha, 0, 255); t->iglass_alpha = CLAMP(t->iglass_alpha, 0, 255); t->glass_blur = CLAMP(t->glass_blur, 0, 16);
    if (!t->sm_right_text) t->sm_right_text = t->classic ? t->text : HEX(0x00136B);
    if (!t->sm_left_text) t->sm_left_text = t->classic ? t->text : BLACK;
    if (!t->sb_track) t->sb_track = t->classic ? t->face : HEX(0xF4F3EE);
    if (!t->sb_thumb_top) t->sb_thumb_top = t->classic ? t->face_light : HEX(0xD8E4FC);
    if (!t->sb_thumb_bot) t->sb_thumb_bot = t->classic ? t->face : HEX(0xB9CDF5);
    if (!t->sb_border) t->sb_border = t->classic ? t->face_dark : HEX(0xA9BCE8);
    if (!t->check) t->check = t->classic ? t->text : HEX(0x21A121);
}

static void add_style(const char *file) {
    if (nstyles >= WRLDSTYLE_MAX) return;
    style_entry_t *st = &styles[nstyles];
    memset(st, 0, sizeof *st);
    strlcpy(st->file, file, sizeof st->file);
    strlcpy(st->name, file, sizeof st->name);
    if (!parse_style(file, &st->base, st, 0)) {
        make_classic_fallback(&st->base);
        klog("wrldstyle: %s." STYLE_EXT " missing, using Classic", file);
    }
    sanitize_style(&st->base);
    nstyles++;
}

void styles_load(void) {
    nstyles = 0;
    theme_generation++;
    for (int i = 0; i < THEME_BUILTIN; i++) add_style(builtin_files[i]);
    vnode_t *d = vfs_resolve(STYLE_DIR, NULL);
    if (d) {
        vfs_sort_children(d);
        for (vnode_t *n = d->child; n; n = n->next) {
            if (n->dir || strcasecmp(vfs_ext(n->name), STYLE_EXT)) continue;
            char f[64]; strlcpy(f, n->name, sizeof f); char *dot = strrchr(f, '.'); if (dot) *dot = 0;
            bool dup = false; for (int i = 0; i < nstyles; i++) if (!strcasecmp(styles[i].file, f)) dup = true;
            if (!dup) add_style(f);
        }
    }
    if (theme_id >= nstyles) theme_id = THEME_LUNA_BLUE;
}

int style_count(void) { if (!nstyles) styles_load(); return nstyles; }
static style_entry_t *st_get(int i) { if (!nstyles) styles_load(); return &styles[CLAMP(i, 0, nstyles - 1)]; }
const char *style_name(int i) { return st_get(i)->name; }
const char *style_file(int i) { return st_get(i)->file; }
const char *style_desc(int i) { return st_get(i)->desc; }
const char *style_wallpaper(int i) { return st_get(i)->wallpaper; }
const theme_t *wrldstyle_base(int i) { return &st_get(i)->base; }
const wrldstyle_field_t *wrldstyle_fields(int *count) {
    if (count) *count = (int)ARRAY_LEN(style_fields);
    return style_fields;
}

int style_find(const char *n) {
    if (!n || !*n) return -1;
    char f[160]; strlcpy(f, path_basename(n), sizeof f);
    char *dot = strrchr(f, '.'); if (dot && !strcasecmp(dot, "." STYLE_EXT)) *dot = 0;
    if (!strcasecmp(f, "Windows Classic")) strlcpy(f, "WRLD Classic", sizeof f);   /* old name */
    int cnt = style_count();
    for (int i = 0; i < cnt; i++) if (!strcasecmp(styles[i].file, f) || !strcasecmp(styles[i].name, f)) return i;
    for (int i = 0; i < cnt; i++) if (!strncasecmp(styles[i].file, f, strlen(f)) || !strncasecmp(styles[i].name, f, strlen(f))) return i;
    return -1;
}

bool wrldstyle_create_file(int base, char *out_path, int path_cap) {
    char path[200], name[48];
    for (int k = 1; k < 100; k++) {
        snprintf(name, sizeof name, "My Style %d", k);
        snprintf(path, sizeof path, STYLE_DIR "\\%s." STYLE_EXT, name);
        if (!vfs_resolve(path, NULL)) break;
    }
    char body[1400];
    snprintf(body, sizeof body,
        "; %s - a THE WRLD OS visual style based on \"%s\".\r\n"
        "; Every value not listed here comes from the Base style. Remove the ';' in\r\n"
        "; front of a line and change the colour, save, then pick the style in\r\n"
        "; Control Panel > Personalization (or double-click this file).\r\n\r\n"
        "[Style]\r\nName=%s\r\nBase=%s\r\nDescription=My own visual style.\r\n\r\n"
        "[Colors]\r\n; title_top=#2E82F8\r\n; title_mid=#0A5BE6\r\n; title_bot=#0049D0\r\n; tb_top=#2A66E0\r\n; tb_bot=#1C47B8\r\n"
        "; start_top=#3C9C3C\r\n; start_bot=#2D7A2D\r\n; select=#316AC5\r\n; desktop_bg=#3A6EA5\r\n"
        "; glass=#74B8FC\r\n; glass_alpha=105\r\n",
        name, style_file(base), name, style_file(base));
    vfs_mkdir_p(STYLE_DIR);
    if (!vfs_write_file(path, body, strlen(body))) return false;
    styles_load();
    if (out_path && path_cap > 0) strlcpy(out_path, path, path_cap);
    return true;
}
