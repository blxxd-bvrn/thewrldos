#ifndef WRLDSTYLE_H
#define WRLDSTYLE_H
/* .WRLDSTYLE file format codebase:
 * Parses, validates, catalogs and creates desktop visual style files
 * (C:\WRLD\Resources\Themes\*.wrldstyle). Completely separate from runtime
 * widget drawing (src/gui/theme.c) and logon skins (src/wrldlogon/). */
#include "gfx.h"

#define STYLE_DIR "C:\\WRLD\\Resources\\Themes"
#define STYLE_EXT "wrldstyle"

/* Built-in visual styles always appear first, in this order; user files follow. */
enum {
    THEME_LUNA_BLUE, THEME_OLIVE, THEME_SILVER, THEME_CLASSIC,
    THEME_AERO, THEME_PLEX, THEME_VISTA, THEME_ROYALE, THEME_METRO,
    THEME_HC_BLACK, THEME_HC_WHITE, THEME_HC_1, THEME_HC_2, THEME_SILVER_X,
    THEME_BUILTIN
};

enum { RENDER_LUNA, RENDER_CLASSIC, RENDER_AERO, RENDER_PLEX, RENDER_METRO, RENDER_SILVERX };

typedef struct {
    int id;
    bool classic;               /* renderer == RENDER_CLASSIC */
    bool high_contrast;         /* accessibility high-contrast style */
    int renderer;
    uint32_t glass, iglass;     /* aero: glass tint; plex: accent glow */
    int glass_alpha, iglass_alpha, glass_blur;
    uint32_t sm_right_text, sm_left_text;
    int title_h, border, cap_btn, menubar_h, taskbar_h;
    uint32_t title_top, title_mid, title_bot, title_hi;
    uint32_t ititle_top, ititle_mid, ititle_bot, ititle_hi;
    uint32_t frame_out, frame_mid, frame_in, iframe_out, iframe_mid, iframe_in;
    uint32_t title_text, title_shadow, ititle_text;
    uint32_t cap_top, cap_bot, cap_border, cap_glyph;
    uint32_t close_top, close_bot;
    uint32_t tb_hi, tb_top, tb_mid, tb_bot, tb_text;
    uint32_t tray_top, tray_bot, tray_border, tray_hi, tray_text;
    uint32_t start_hi, start_top, start_bot, start_text, start_shadow;
    uint32_t tbtn_top, tbtn_bot, tbtn_border, tbtn_act_top, tbtn_act_bot, tbtn_text, tbtn_hot;
    uint32_t sm_head_top, sm_head_bot, sm_head_text, sm_border, sm_left, sm_right, sm_right_line, sm_foot_top, sm_foot_bot, sm_accent, sm_foot_text;
    uint32_t face, face_dark, face_light, window_bg, text, gray_text;
    uint32_t select, select_text, hot, hot_text;
    uint32_t btn_border, btn_top, btn_bot, btn_hot_a, btn_hot_b, btn_focus;
    uint32_t sb_track, sb_thumb_top, sb_thumb_bot, sb_border;   /* scrollbar */
    uint32_t check;                                             /* check/radio accent */
    uint32_t pane_top, pane_bot, pane_head_top, pane_head_bot, pane_head_text, pane_body, pane_link;
    uint32_t link, link_head;
    uint32_t desktop_bg;
    uint32_t menu_bg, menu_border;
} theme_t;

typedef struct {
    const char *name;
    uint16_t off;
    char kind;                  /* 'i' integer metric, 'c' ARGB colour */
    bool shift;                 /* hue/tone adjustment applies */
} wrldstyle_field_t;

void styles_load(void);                 /* (re)scan STYLE_DIR */
int style_count(void);
const char *style_name(int i);          /* display name, e.g. "Luna (Blue)" */
const char *style_file(int i);          /* file name without extension, e.g. "Luna Blue" */
const char *style_desc(int i);
const char *style_wallpaper(int i);     /* suggested wallpaper name or "" */
int style_find(const char *name);       /* by file name, display name or path; -1 if none */
const theme_t *wrldstyle_base(int i);   /* base parsed theme_t for style i */
const wrldstyle_field_t *wrldstyle_fields(int *count);
bool wrldstyle_create_file(int base, char *out_path, int path_cap);

#endif
