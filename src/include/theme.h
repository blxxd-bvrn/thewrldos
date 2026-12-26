#ifndef THEME_H
#define THEME_H
#include "gfx.h"
#include "wrldstyle.h"

#define THEME_COUNT style_count()

extern theme_t T;
extern int theme_id, theme_hue;
extern bool dark_mode;             /* dark windows, menus and apps */
extern bool theme_transparency;    /* glass transparency for Aero and Aero-like themes */
void theme_apply(int id, int hue);
bool theme_high_contrast_active(void);
bool theme_visual_styles_active(void);   /* a visual style (not Classic/High Contrast) is active */
void theme_high_contrast_set(bool on);   /* accessibility High Contrast on/off */
extern int theme_sat, theme_light;             /* -100..100 / -60..60, applied with the hue */
void theme_set_tone(int sat, int light);
void theme_compute(int id, int hue, theme_t *out);
uint32_t theme_text_on(uint32_t bg);            /* readable text for tinted shell panels */
/* advanced per-role colour overrides */
int theme_role_count(void);
const char *theme_role_name(int i);
uint32_t theme_role_color(int i);              /* 0 = automatic */
bool theme_role_is_set(int i);
uint32_t theme_role_effective(int i);          /* override or the current style colour */
extern uint32_t theme_generation;      /* changes whenever a rendered preview of a style would */
void theme_role_set(int i, uint32_t color);
void theme_role_clear(int i);
void theme_role_clear_all(void);
void theme_overrides_load(void);
void theme_overrides_save(void);

/* decorated drawing helpers */
void draw_window_frame(canvas_t *c, rect_t r, const char *title, int icon, bool active, int flags, int hot_btn, int pressed_btn, int state);
void draw_button(canvas_t *c, rect_t r, const char *label, bool hot, bool pressed, bool focus, bool enabled);
void draw_sunken_box(canvas_t *c, rect_t r, uint32_t bg);
void draw_check(canvas_t *c, int x, int y, bool checked, bool hot);
void draw_radio(canvas_t *c, int x, int y, bool checked, bool hot);
void draw_scrollbar(canvas_t *c, rect_t r, int total, int visible, int pos, bool vertical);
void draw_progress(canvas_t *c, rect_t r, int pct);
void draw_group(canvas_t *c, rect_t r, const char *label);
void draw_tab(canvas_t *c, rect_t r, const char *label, bool active, bool hot);
void draw_menu_panel(canvas_t *c, rect_t r);
void draw_arrow(canvas_t *c, int x, int y, int dir, uint32_t col); /* 0 up 1 down 2 left 3 right */
rect_t caption_button_rect(rect_t win, int flags, int kind);      /* kind 0 min, 1 max, 3 close; w=0 if absent */
void draw_glass(canvas_t *c, int x, int y, int w, int h, uint32_t tint, int alpha, int blur);
#endif
