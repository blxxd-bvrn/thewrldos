/* Software rasteriser: framebuffer, primitives, anti-aliased fonts, icons, cursors */
#include "kernel.h"
#include "fs.h"
#include "gfx.h"
#include "theme.h"
#include "ttf.h"
#include "text.h"
#include "basicfb.h"

canvas_t screen;
int SCREEN_W, SCREEN_H;
fb_info_t fb_info;
static basicfb_t display;
static uint32_t *display_shadow;
static size_t display_shadow_size;
static int cur_x = -100, cur_y = -100, cur_kind;

static void display_damage(void *unused, int x, int y, int w, int h) { (void)unused; video_update(x, y, w, h); }

/* ---------------- canvas ---------------- */
void canvas_init(canvas_t *c, uint32_t *px, int w, int h) { c->px = px; c->w = w; c->h = h; c->stride = w; c->clip = R(0, 0, w, h); c->clip_rgn = NULL; c->clip_rgn_n = 0; }
/* NULL when memory runs out (the drawing functions ignore a NULL canvas) */
canvas_t *canvas_new(int w, int h) {
    if (w < 1) w = 1; if (h < 1) h = 1;
    if ((uint64_t)w * h > 0x1FFFFFFFull / 4) return NULL;
    canvas_t *c = kzalloc(sizeof(canvas_t));
    uint32_t *px = c ? kmalloc((size_t)w * h * 4) : NULL;
    if (!px) { kfree(c); return NULL; }
    canvas_init(c, px, w, h);
    memset32(c->px, 0xFFFFFFFF, w * h);
    return c;
}
void canvas_free(canvas_t *c) { if (!c) return; kfree(c->px); kfree(c); }
void canvas_resize(canvas_t *c, int w, int h) {
    if (w < 1) w = 1; if (h < 1) h = 1;
    if (!c || (w == c->w && h == c->h)) return;
    /* no wider and it fits in the current allocation: move the rows down in place (a window
     * shrinking needs no second buffer, which matters when memory is short) */
    if (c->px && w <= c->w && c->stride == c->w && (uint64_t)w * h * 4 <= kmalloc_usable(c->px)) {
        int ch = MIN(h, c->h);
        for (int y = 0; y < ch; y++) memmove(c->px + (size_t)y * w, c->px + (size_t)y * c->stride, (size_t)w * 4);
        if (h > ch) memset32(c->px + (size_t)ch * w, 0xFFFFFFFF, (size_t)(h - ch) * w);
        canvas_init(c, c->px, w, h);
        return;
    }
    uint32_t *n = (uint64_t)w * h <= 0x1FFFFFFFull / 4 ? kmalloc((size_t)w * h * 4) : NULL;
    if (!n) return;                                   /* out of memory: the canvas keeps its old size */
    memset32(n, 0xFFFFFFFF, w * h);
    int cw = MIN(w, c->w), ch = MIN(h, c->h);
    for (int y = 0; y < ch; y++) memcpy(n + y * w, c->px + y * c->stride, cw * 4);
    kfree(c->px);
    canvas_init(c, n, w, h);
}
rect_t rect_intersect(rect_t a, rect_t b) {
    int x0 = MAX(a.x, b.x), y0 = MAX(a.y, b.y);
    int x1 = MIN(a.x + a.w, b.x + b.w), y1 = MIN(a.y + a.h, b.y + b.h);
    if (x1 <= x0 || y1 <= y0) return R(x0, y0, 0, 0);
    return R(x0, y0, x1 - x0, y1 - y0);
}
void canvas_set_clip(canvas_t *c, rect_t r) { if (!c) return; c->clip = rect_intersect(r, R(0, 0, c->w, c->h)); c->clip_rgn = NULL; c->clip_rgn_n = 0; }
void canvas_reset_clip(canvas_t *c) { if (!c) return; c->clip = R(0, 0, c->w, c->h); c->clip_rgn = NULL; c->clip_rgn_n = 0; }
rect_t canvas_push_clip(canvas_t *c, rect_t r) { if (!c) return r; rect_t old = c->clip; c->clip = rect_intersect(old, r); return old; }

void gfx_init(void) {
    SCREEN_W = fb_info.width; SCREEN_H = fb_info.height;
    canvas_init(&screen, kmalloc(SCREEN_W * SCREEN_H * 4), SCREEN_W, SCREEN_H);
    if (!screen.px) panic("Not enough RAM for the display back buffer");
    memset32(screen.px, 0xFF000000, SCREEN_W * SCREEN_H);
    gfx_refresh_framebuffer();
}

/* change the screen resolution: switch the adapter, then resize the back buffer */
void (*gfx_resized_hook)(void);
void gfx_refresh_framebuffer(void) {
    size_t need = (size_t)fb_info.width * fb_info.height * 4;
    if (display_shadow_size < need) {
        kfree(display_shadow); display_shadow = NULL; display_shadow_size = 0;
        if (need <= 64u * 1024 * 1024 && (uint64_t)mm_used() + need + 16u * 1024 * 1024 < mm_total()) {
            display_shadow = kmalloc(need); if (display_shadow) display_shadow_size = need;
        }
    }
    basicfb_mode_t m = { fb_info.width, fb_info.height, fb_info.pitch, fb_info.bpp,
        fb_info.red_pos, fb_info.red_bits, fb_info.green_pos, fb_info.green_bits, fb_info.blue_pos, fb_info.blue_bits,
        fb_info.out_width, fb_info.out_height };
    if (!basicfb_bind(&display, (void *)fb_info.addr, &m, display_shadow, display_shadow_size, fb_info.write_combining, display_damage, NULL))
        panic("Invalid display-driver framebuffer layout");
    cur_x = cur_y = -100; cur_kind = CURSOR_ARROW;
    klog("basicdisplay: presenter %s, %s, history %u KiB%s%ux%u", display.streaming ? "SSE2 streaming / native packing" : "native word copies / packing",
        display.shadow ? "32x16 changed-region tracking" : "full-copy low-memory fallback", (uint32_t)(display_shadow_size / 1024),
        fb_info.out_width ? " scaled to " : " at ", fb_info.out_width ? fb_info.out_width : fb_info.width,
        fb_info.out_height ? fb_info.out_height : fb_info.height);
}
bool gfx_set_resolution(int w, int h) {
    if (w == SCREEN_W && h == SCREEN_H) return true;
    if (!video_mode_ok(w, h)) return false;
    uint32_t *pixels = kmalloc((size_t)w * h * 4);
    if (!pixels) return false;
    if (!video_set_mode(w, h)) { kfree(pixels); return false; }
    kfree(screen.px);
    SCREEN_W = w; SCREEN_H = h;
    canvas_init(&screen, pixels, w, h);
    memset32(screen.px, 0xFF000000, w * h);
    gfx_refresh_framebuffer();
    if (gfx_resized_hook) gfx_resized_hook();
    return true;
}

/* ---------------- colour ---------------- */
uint32_t mix(uint32_t a, uint32_t b, int t) {
    int r = C_R(a) + ((C_R(b) - C_R(a)) * t) / 255;
    int g = C_G(a) + ((C_G(b) - C_G(a)) * t) / 255;
    int bl = C_B(a) + ((C_B(b) - C_B(a)) * t) / 255;
    return RGB(r, g, bl);
}
uint32_t lighten(uint32_t c, int amt) { return mix(c, WHITE, amt); }
uint32_t darken(uint32_t c, int amt) { return mix(c, BLACK, amt); }
void rgb_to_hsv(uint32_t c, int *h, int *s, int *v) {
    int r = C_R(c), g = C_G(c), b = C_B(c);
    int mx = MAX(r, MAX(g, b)), mn = MIN(r, MIN(g, b)), d = mx - mn;
    *v = mx; *s = mx ? d * 255 / mx : 0;
    if (!d) { *h = 0; return; }
    int hh;
    if (mx == r) hh = 60 * (g - b) / d;
    else if (mx == g) hh = 120 + 60 * (b - r) / d;
    else hh = 240 + 60 * (r - g) / d;
    if (hh < 0) hh += 360;
    *h = hh;
}
uint32_t hsv_to_rgb(int h, int s, int v) {
    h %= 360; if (h < 0) h += 360;
    int region = h / 60, rem = (h % 60) * 255 / 60;
    int p = v * (255 - s) / 255, q = v * (255 - (s * rem) / 255) / 255, t = v * (255 - (s * (255 - rem)) / 255) / 255;
    switch (region) {
    case 0: return RGB(v, t, p); case 1: return RGB(q, v, p); case 2: return RGB(p, v, t);
    case 3: return RGB(p, q, v); case 4: return RGB(t, p, v); default: return RGB(v, p, q);
    }
}
uint32_t hue_shift(uint32_t c, int deg) {
    if (!deg) return c;
    int h, s, v; rgb_to_hsv(c, &h, &s, &v);
    if (s < 12) return c;
    return (c & 0xFF000000u) | (hsv_to_rgb(h + deg, s, v) & 0xFFFFFF);
}

/* saturation and lightness, -100..100 each: 0 leaves the colour unchanged,
 * saturation -100 gives grey, lightness +-100 gives white / black */
uint32_t color_adjust(uint32_t c, int sat, int light) {
    if (!sat && !light) return c;
    int r = C_R(c), g = C_G(c), b = C_B(c);
    if (sat) {
        int y = (r * 77 + g * 150 + b * 29) >> 8, f = 100 + CLAMP(sat, -100, 100);
        r = CLAMP(y + (r - y) * f / 100, 0, 255); g = CLAMP(y + (g - y) * f / 100, 0, 255); b = CLAMP(y + (b - y) * f / 100, 0, 255);
    }
    if (light > 0) { light = MIN(light, 100); r += (255 - r) * light / 100; g += (255 - g) * light / 100; b += (255 - b) * light / 100; }
    else if (light < 0) { light = MIN(-light, 100); r -= r * light / 100; g -= g * light / 100; b -= b * light / 100; }
    return (c & 0xFF000000u) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

/* ---------------- primitives ---------------- */
void gfx_clear(canvas_t *c, uint32_t col) { if (!c) return;
    if (c->clip_rgn && c->clip_rgn_n > 0) { fill_rect(c, 0, 0, c->w, c->h, col); return; }
    if (c->clip.x == 0 && c->clip.y == 0 && c->clip.w == c->w && c->clip.h == c->h) {
        for (int y = 0; y < c->h; y++) memset32(c->px + y * c->stride, col, c->w);
        return;
    }
    fill_rect(c, 0, 0, c->w, c->h, col);
}
void put_pixel(canvas_t *c, int x, int y, uint32_t col) { if (!c) return; if (canvas_in_clip(c, x, y)) c->px[y * c->stride + x] = col; }
uint32_t get_pixel(canvas_t *c, int x, int y) { if (!c) return 0; if (x < 0 || y < 0 || x >= c->w || y >= c->h) return 0; return c->px[y * c->stride + x]; }
static inline uint32_t blend(uint32_t d, uint32_t s, int a) {
    uint32_t rb = ((s & 0xFF00FF) * a + (d & 0xFF00FF) * (255 - a)) >> 8;
    uint32_t g = ((s & 0x00FF00) * a + (d & 0x00FF00) * (255 - a)) >> 8;
    return 0xFF000000u | (rb & 0xFF00FF) | (g & 0x00FF00);
}
void blend_pixel(canvas_t *c, int x, int y, uint32_t col, int a) { if (!c) return;
    if (!canvas_in_clip(c, x, y) || a <= 0) return;
    uint32_t *p = &c->px[y * c->stride + x];
    *p = a >= 255 ? (col | 0xFF000000u) : blend(*p, col, a);
}
static void fill_rect_part(canvas_t *c, rect_t r, uint32_t col) {
    for (int j = 0; j < r.h; j++) memset32(c->px + (r.y + j) * c->stride + r.x, col, r.w);
}
static void blend_rect_part(canvas_t *c, rect_t r, uint32_t col, int a) {
    for (int j = 0; j < r.h; j++) { uint32_t *p = c->px + (r.y + j) * c->stride + r.x; for (int i = 0; i < r.w; i++) p[i] = blend(p[i], col, a); }
}
void fill_rect(canvas_t *c, int x, int y, int w, int h, uint32_t col) { if (!c) return;
    rect_t req = R(x, y, w, h);
    if (!c->clip_rgn || c->clip_rgn_n <= 0) { rect_t r = rect_intersect(req, c->clip); fill_rect_part(c, r, col); return; }
    for (int i = 0; i < c->clip_rgn_n; i++) {
        rect_t r = rect_intersect(rect_intersect(req, c->clip_rgn[i]), c->clip);
        if (r.w > 0 && r.h > 0) fill_rect_part(c, r, col);
    }
}
void blend_rect(canvas_t *c, int x, int y, int w, int h, uint32_t col, int a) { if (!c) return;
    rect_t req = R(x, y, w, h);
    if (!c->clip_rgn || c->clip_rgn_n <= 0) { rect_t r = rect_intersect(req, c->clip); blend_rect_part(c, r, col, a); return; }
    for (int i = 0; i < c->clip_rgn_n; i++) {
        rect_t r = rect_intersect(rect_intersect(req, c->clip_rgn[i]), c->clip);
        if (r.w > 0 && r.h > 0) blend_rect_part(c, r, col, a);
    }
}
void hline(canvas_t *c, int x, int y, int w, uint32_t col) { fill_rect(c, x, y, w, 1, col); }
void vline(canvas_t *c, int x, int y, int h, uint32_t col) { fill_rect(c, x, y, 1, h, col); }
void draw_rect(canvas_t *c, int x, int y, int w, int h, uint32_t col) { if (!c) return;
    hline(c, x, y, w, col); hline(c, x, y + h - 1, w, col); vline(c, x, y, h, col); vline(c, x + w - 1, y, h, col);
}
void dotted_rect(canvas_t *c, int x, int y, int w, int h, uint32_t col) { if (!c) return;
    for (int i = 0; i < w; i += 2) { put_pixel(c, x + i, y, col); put_pixel(c, x + i, y + h - 1, col); }
    for (int i = 0; i < h; i += 2) { put_pixel(c, x, y + i, col); put_pixel(c, x + w - 1, y + i, col); }
}
void gradient_v(canvas_t *c, int x, int y, int w, int h, uint32_t c1, uint32_t c2) { if (!c) return;
    for (int j = 0; j < h; j++) hline(c, x, y + j, w, mix(c1, c2, h > 1 ? j * 255 / (h - 1) : 0));
}
void gradient_v3(canvas_t *c, int x, int y, int w, int h, uint32_t c1, uint32_t c2, uint32_t c3, int mid) { if (!c) return;
    if (mid < 1) mid = 1; if (mid > h - 1) mid = h - 1;
    gradient_v(c, x, y, w, mid, c1, c2);
    gradient_v(c, x, y + mid, w, h - mid, c2, c3);
}
void gradient_h(canvas_t *c, int x, int y, int w, int h, uint32_t c1, uint32_t c2) { if (!c) return;
    for (int i = 0; i < w; i++) vline(c, x + i, y, h, mix(c1, c2, w > 1 ? i * 255 / (w - 1) : 0));
}
/* rounded-corner coverage: returns horizontal inset for row j of an r-radius corner */
static int corner_inset(int j, int r) {
    if (j >= r) return 0;
    int dy = r - j;
    int dx = 0; while ((dx + 1) * (dx + 1) + dy * dy <= r * r + r) dx++;
    return r - dx;
}
void fill_round_rect(canvas_t *c, int x, int y, int w, int h, int r, uint32_t col) { if (!c) return;
    if (r * 2 > h) r = h / 2; if (r * 2 > w) r = w / 2;
    for (int j = 0; j < h; j++) {
        int in = 0;
        if (j < r) in = corner_inset(j, r); else if (j >= h - r) in = corner_inset(h - 1 - j, r);
        hline(c, x + in, y + j, w - 2 * in, col);
    }
}
void fill_round_rect_blend(canvas_t *c, int x, int y, int w, int h, int r, uint32_t col, int alpha) { if (!c) return;
    if (r * 2 > h) r = h / 2; if (r * 2 > w) r = w / 2;
    for (int j = 0; j < h; j++) {
        int in = 0;
        if (j < r) in = corner_inset(j, r); else if (j >= h - r) in = corner_inset(h - 1 - j, r);
        blend_rect(c, x + in, y + j, w - 2 * in, 1, col, alpha);
    }
}
void gradient_round_rect(canvas_t *c, int x, int y, int w, int h, int r, uint32_t c1, uint32_t c2) { if (!c) return;
    if (r * 2 > h) r = h / 2; if (r * 2 > w) r = w / 2;
    for (int j = 0; j < h; j++) {
        int in = 0;
        if (j < r) in = corner_inset(j, r); else if (j >= h - r) in = corner_inset(h - 1 - j, r);
        hline(c, x + in, y + j, w - 2 * in, mix(c1, c2, h > 1 ? j * 255 / (h - 1) : 0));
    }
}
static int rr_inset(int j, int h, int r) {
    if (j < 0 || j >= h) return 1 << 20;
    if (j < r) return corner_inset(j, r);
    if (j >= h - r) return corner_inset(h - 1 - j, r);
    return 0;
}
void draw_round_rect(canvas_t *c, int x, int y, int w, int h, int r, uint32_t col) { if (!c) return;
    if (r * 2 > h) r = h / 2; if (r * 2 > w) r = w / 2;
    for (int j = 0; j < h; j++) {
        int in = rr_inset(j, h, r);
        if (j == 0 || j == h - 1) { hline(c, x + in, y + j, w - 2 * in, col); continue; }
        int up = rr_inset(j - 1, h, r), dn = rr_inset(j + 1, h, r);
        int span = MAX(MAX(up, dn) - in, 1);
        hline(c, x + in, y + j, span, col);
        hline(c, x + w - in - span, y + j, span, col);
    }
}
void draw_line(canvas_t *c, int x0, int y0, int x1, int y1, uint32_t col) { if (!c) return;
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = -(y1 > y0 ? y1 - y0 : y0 - y1), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        put_pixel(c, x0, y0, col);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}
void fill_circle(canvas_t *c, int cx, int cy, int r, uint32_t col) { if (!c) return;
    for (int y = -r; y <= r; y++) { int dx = 0; while ((dx + 1) * (dx + 1) + y * y <= r * r) dx++; hline(c, cx - dx, cy + y, dx * 2 + 1, col); }
}
void draw_thick_line(canvas_t *c, int x0, int y0, int x1, int y1, int t, uint32_t col) { if (!c) return;
    if (t <= 1) { draw_line(c, x0, y0, x1, y1, col); return; }
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int n = MAX(dx, dy); if (!n) n = 1;
    for (int i = 0; i <= n; i++) fill_circle(c, x0 + (x1 - x0) * i / n, y0 + (y1 - y0) * i / n, t / 2, col);
}
void draw_circle(canvas_t *c, int cx, int cy, int r, uint32_t col) { if (!c) return;
    int x = r, y = 0, e = 0;
    while (x >= y) {
        put_pixel(c, cx + x, cy + y, col); put_pixel(c, cx + y, cy + x, col); put_pixel(c, cx - y, cy + x, col); put_pixel(c, cx - x, cy + y, col);
        put_pixel(c, cx - x, cy - y, col); put_pixel(c, cx - y, cy - x, col); put_pixel(c, cx + y, cy - x, col); put_pixel(c, cx + x, cy - y, col);
        y++; e += 1 + 2 * y; if (2 * (e - x) + 1 > 0) { x--; e += 1 - 2 * x; }
    }
}
void bevel(canvas_t *c, int x, int y, int w, int h, bool raised) { if (!c) return;
    uint32_t hi = raised ? T.face_light : T.face_dark, lo = raised ? T.face_dark : T.face_light;
    hline(c, x, y, w, hi); vline(c, x, y, h, hi);
    hline(c, x, y + h - 1, w, lo); vline(c, x + w - 1, y, h, lo);
}
void bevel_deep(canvas_t *c, int x, int y, int w, int h, bool raised) { if (!c) return;
    uint32_t edge = mix(T.face_dark, BLACK, 128);
    if (raised) {
        hline(c, x, y, w - 1, T.face_light); vline(c, x, y, h - 1, T.face_light);
        hline(c, x, y + h - 1, w, edge); vline(c, x + w - 1, y, h, edge);
        hline(c, x + 1, y + h - 2, w - 2, T.face_dark); vline(c, x + w - 2, y + 1, h - 2, T.face_dark);
    } else {
        hline(c, x, y, w - 1, T.face_dark); vline(c, x, y, h - 1, T.face_dark);
        hline(c, x + 1, y + 1, w - 3, edge); vline(c, x + 1, y + 1, h - 3, edge);
        hline(c, x, y + h - 1, w, T.face_light); vline(c, x + w - 1, y, h, T.face_light);
        hline(c, x + 1, y + h - 2, w - 2, T.face); vline(c, x + w - 2, y + 1, h - 2, T.face);
    }
}
static void blit_part(canvas_t *dst, int dx, int dy, canvas_t *src, int sx, int sy, rect_t r) {
    for (int j = 0; j < r.h; j++) {
        int syy = sy + (r.y - dy) + j, sxx = sx + (r.x - dx);
        if (syy < 0 || syy >= src->h) continue;
        int n = r.w; if (sxx + n > src->w) n = src->w - sxx;
        if (n <= 0 || sxx < 0) continue;
        memcpy(dst->px + (r.y + j) * dst->stride + r.x, src->px + syy * src->stride + sxx, n * 4);
    }
}
static void blit_alpha_part(canvas_t *dst, int dx, int dy, canvas_t *src, int alpha, rect_t r) {
    for (int j = 0; j < r.h; j++) {
        uint32_t *d = dst->px + (r.y + j) * dst->stride + r.x;
        uint32_t *s = src->px + (r.y - dy + j) * src->stride + (r.x - dx);
        for (int i = 0; i < r.w; i++) d[i] = blend(d[i], s[i], alpha);
    }
}
void blit(canvas_t *dst, int dx, int dy, canvas_t *src, int sx, int sy, int w, int h) { if (!dst || !src) return;
    rect_t req = R(dx, dy, w, h);
    if (!dst->clip_rgn || dst->clip_rgn_n <= 0) {
        blit_part(dst, dx, dy, src, sx, sy, rect_intersect(req, dst->clip));
        return;
    }
    for (int i = 0; i < dst->clip_rgn_n; i++) {
        rect_t r = rect_intersect(rect_intersect(req, dst->clip_rgn[i]), dst->clip);
        if (r.w > 0 && r.h > 0) blit_part(dst, dx, dy, src, sx, sy, r);
    }
}
void blit_alpha(canvas_t *dst, int dx, int dy, canvas_t *src, int alpha) { if (!dst || !src) return;
    if (alpha <= 0) return;
    if (alpha >= 255) { blit(dst, dx, dy, src, 0, 0, src->w, src->h); return; }
    rect_t req = R(dx, dy, src->w, src->h);
    if (!dst->clip_rgn || dst->clip_rgn_n <= 0) {
        blit_alpha_part(dst, dx, dy, src, alpha, rect_intersect(req, dst->clip));
        return;
    }
    for (int i = 0; i < dst->clip_rgn_n; i++) {
        rect_t r = rect_intersect(rect_intersect(req, dst->clip_rgn[i]), dst->clip);
        if (r.w > 0 && r.h > 0) blit_alpha_part(dst, dx, dy, src, alpha, r);
    }
}
void flood_fill(canvas_t *c, int x, int y, uint32_t col) { if (!c) return;
    if (x < 0 || y < 0 || x >= c->w || y >= c->h) return;
    if (!canvas_in_clip(c, x, y)) return;
    uint32_t target = c->px[y * c->stride + x];
    if (target == col) return;
    int x0 = MAX(0, c->clip.x), y0 = MAX(0, c->clip.y);
    int x1 = MIN(c->w, c->clip.x + c->clip.w), y1 = MIN(c->h, c->clip.y + c->clip.h);
    int cap = c->w * c->h;
    int *stack = kmalloc(cap * sizeof(int) < 4 * 1024 * 1024 ? cap * sizeof(int) : 4 * 1024 * 1024);
    int max = (cap * sizeof(int) < 4 * 1024 * 1024 ? cap : 1024 * 1024), sp = 0;
    stack[sp++] = y * c->w + x;
    while (sp) {
        int p = stack[--sp], px = p % c->w, py = p / c->w;
        if (!canvas_in_clip(c, px, py)) continue;
        int l = px; while (l > x0 && c->px[py * c->stride + l - 1] == target) l--;
        int r = px; while (r < x1 - 1 && c->px[py * c->stride + r + 1] == target) r++;
        for (int i = l; i <= r; i++) {
            if (!canvas_in_clip(c, i, py)) continue;
            c->px[py * c->stride + i] = col;
            if (py > y0 && canvas_in_clip(c, i, py - 1) && c->px[(py - 1) * c->stride + i] == target && sp < max) stack[sp++] = (py - 1) * c->w + i;
            if (py < y1 - 1 && canvas_in_clip(c, i, py + 1) && c->px[(py + 1) * c->stride + i] == target && sp < max) stack[sp++] = (py + 1) * c->w + i;
        }
    }
    kfree(stack);
}

/* ---------------- fonts ---------------- */
typedef struct PACKED { uint8_t w, h; int8_t xoff, yoff; uint8_t adv, pad; uint32_t off; } glyph_t;
typedef struct { int height, ascent, descent; const glyph_t *g; const uint8_t *data; } font_t;
extern const uint8_t asset_fonts[], asset_icons[], asset_icons_mac[], asset_icons_xp[];
static font_t fonts[FONT_COUNT];
static bool fonts_loaded;
static void fonts_load(void) {
    const uint8_t *p = asset_fonts;
    uint32_t n = *(const uint32_t *)p; p += 4;
    for (uint32_t i = 0; i < n && i < FONT_COUNT; i++) {
        uint32_t len = *(const uint32_t *)p; p += 4;
        const int16_t *h = (const int16_t *)p;
        fonts[i].height = h[0]; fonts[i].ascent = h[1]; fonts[i].descent = h[2];
        fonts[i].g = (const glyph_t *)(p + 8);
        fonts[i].data = p + 8 + 224 * sizeof(glyph_t) + 4;     /* glyphs for 32..255 */
        p += len;
    }
    fonts_loaded = true;
}
/* fonts past the generated set are TrueType sizes only; before the font files
 * are loaded they are drawn with the nearest bitmap */
static const uint8_t ext_fallback[FONT_ALL - FONT_COUNT] = { [FONT_DISPLAY_BI - FONT_COUNT] = FONT_HUGE, [FONT_DISPLAY - FONT_COUNT] = FONT_LOGO };
/* fonts made on demand (font_sized): any size of any installed family/style */
#define FONT_DYN_MAX 256
static font_t dyn_fonts[FONT_DYN_MAX];
static bool dyn_ok[FONT_DYN_MAX];               /* metrics taken from the loaded face */
static int dyn_n;
static void dyn_metrics(int i);
static inline font_t *F(int f) {
    if (!fonts_loaded) fonts_load();
    if (f >= FONT_ALL && f < FONT_ALL + dyn_n) { if (!dyn_ok[f - FONT_ALL]) dyn_metrics(f - FONT_ALL); return &dyn_fonts[f - FONT_ALL]; }
    if (f >= FONT_COUNT && f < FONT_ALL) f = ext_fallback[f - FONT_COUNT];
    if (f < 0 || f >= FONT_COUNT) f = FONT_UI;
    return &fonts[f];
}
int font_height(int f) { return F(f)->height; }
int font_ascent(int f) { return F(f)->ascent; }
static inline const glyph_t *glyph(font_t *f, char ch) {
    uint8_t c = (uint8_t)ch;
    if (c < 32 || (c > 126 && c < 160)) c = '?';    /* Latin-1 160..255 are drawn */
    return &f->g[c - 32];
}

/* ---------------- scalable fonts ---------------- */
/* The bitmaps above are the fallback: before the file system is up, and if the
 * font files are missing, text is drawn exactly as it always was. Once the VFS
 * is available, the bundled free TrueType families in C:\WRLD\Fonts are loaded
 * and drawn by the TrueType engine: any size, anti-aliased, and every character
 * the font covers, read as UTF-8. All faces are real Regular/Bold/Italic/
 * BoldItalic TTF files; Noto Naskh Arabic stays the Arabic fallback face. */
enum {
    TF_REGULAR, TF_BOLD, TF_ITALIC, TF_BOLD_ITALIC, TF_MONO, TF_ARABIC,
    TF_SERIF, TF_SERIF_BOLD, TF_SERIF_ITALIC, TF_SERIF_BOLD_ITALIC,
    TF_MONO_BOLD, TF_MONO_ITALIC, TF_MONO_BOLD_ITALIC,
    TF_LATO_R, TF_LATO_B, TF_LATO_I, TF_LATO_BI,
    TF_PTSANS_R, TF_PTSANS_B, TF_PTSANS_I, TF_PTSANS_BI,
    TF_PTSERIF_R, TF_PTSERIF_B, TF_PTSERIF_I, TF_PTSERIF_BI,
    TF_CRIMSON_R, TF_CRIMSON_B, TF_CRIMSON_I, TF_CRIMSON_BI,
    TF_IBMPLEXMONO_R, TF_IBMPLEXMONO_B, TF_IBMPLEXMONO_I, TF_IBMPLEXMONO_BI,
    TF_COMIC_R, TF_COMIC_B, TF_COMIC_I, TF_COMIC_BI,
    TF_COURIERPRIME_R, TF_COURIERPRIME_B, TF_COURIERPRIME_I, TF_COURIERPRIME_BI,
    TF_ATKINSON_R, TF_ATKINSON_B, TF_ATKINSON_I, TF_ATKINSON_BI,
    TF_UBUNTU_R, TF_UBUNTU_B, TF_UBUNTU_I, TF_UBUNTU_BI,
    TF_FIRA_R, TF_FIRA_B, TF_FIRA_I, TF_FIRA_BI,
    TF_SPACEMONO_R, TF_SPACEMONO_B, TF_SPACEMONO_I, TF_SPACEMONO_BI,
    TF_FACE_COUNT
};

static const char *const ttf_files[TF_FACE_COUNT] = {
    [TF_REGULAR] = "LiberationSans-Regular.ttf",
    [TF_BOLD] = "LiberationSans-Bold.ttf",
    [TF_ITALIC] = "LiberationSans-Italic.ttf",
    [TF_BOLD_ITALIC] = "LiberationSans-BoldItalic.ttf",
    [TF_MONO] = "LiberationMono-Regular.ttf",
    [TF_ARABIC] = "NotoNaskhArabic-Regular.ttf",
    [TF_SERIF] = "LiberationSerif-Regular.ttf",
    [TF_SERIF_BOLD] = "LiberationSerif-Bold.ttf",
    [TF_SERIF_ITALIC] = "LiberationSerif-Italic.ttf",
    [TF_SERIF_BOLD_ITALIC] = "LiberationSerif-BoldItalic.ttf",
    [TF_MONO_BOLD] = "LiberationMono-Bold.ttf",
    [TF_MONO_ITALIC] = "LiberationMono-Italic.ttf",
    [TF_MONO_BOLD_ITALIC] = "LiberationMono-BoldItalic.ttf",
    [TF_LATO_R] = "Lato-Regular.ttf", [TF_LATO_B] = "Lato-Bold.ttf",
    [TF_LATO_I] = "Lato-Italic.ttf", [TF_LATO_BI] = "Lato-BoldItalic.ttf",
    [TF_PTSANS_R] = "PT_Sans-Web-Regular.ttf", [TF_PTSANS_B] = "PT_Sans-Web-Bold.ttf",
    [TF_PTSANS_I] = "PT_Sans-Web-Italic.ttf", [TF_PTSANS_BI] = "PT_Sans-Web-BoldItalic.ttf",
    [TF_PTSERIF_R] = "PT_Serif-Web-Regular.ttf", [TF_PTSERIF_B] = "PT_Serif-Web-Bold.ttf",
    [TF_PTSERIF_I] = "PT_Serif-Web-Italic.ttf", [TF_PTSERIF_BI] = "PT_Serif-Web-BoldItalic.ttf",
    [TF_CRIMSON_R] = "CrimsonText-Regular.ttf", [TF_CRIMSON_B] = "CrimsonText-Bold.ttf",
    [TF_CRIMSON_I] = "CrimsonText-Italic.ttf", [TF_CRIMSON_BI] = "CrimsonText-BoldItalic.ttf",
    [TF_IBMPLEXMONO_R] = "IBMPlexMono-Regular.ttf", [TF_IBMPLEXMONO_B] = "IBMPlexMono-Bold.ttf",
    [TF_IBMPLEXMONO_I] = "IBMPlexMono-Italic.ttf", [TF_IBMPLEXMONO_BI] = "IBMPlexMono-BoldItalic.ttf",
    [TF_COMIC_R] = "ComicNeue-Regular.ttf", [TF_COMIC_B] = "ComicNeue-Bold.ttf",
    [TF_COMIC_I] = "ComicNeue-Italic.ttf", [TF_COMIC_BI] = "ComicNeue-BoldItalic.ttf",
    [TF_COURIERPRIME_R] = "CourierPrime-Regular.ttf", [TF_COURIERPRIME_B] = "CourierPrime-Bold.ttf",
    [TF_COURIERPRIME_I] = "CourierPrime-Italic.ttf", [TF_COURIERPRIME_BI] = "CourierPrime-BoldItalic.ttf",
    [TF_ATKINSON_R] = "AtkinsonHyperlegible-Regular.ttf", [TF_ATKINSON_B] = "AtkinsonHyperlegible-Bold.ttf",
    [TF_ATKINSON_I] = "AtkinsonHyperlegible-Italic.ttf", [TF_ATKINSON_BI] = "AtkinsonHyperlegible-BoldItalic.ttf",
    [TF_UBUNTU_R] = "Ubuntu-Regular.ttf", [TF_UBUNTU_B] = "Ubuntu-Bold.ttf",
    [TF_UBUNTU_I] = "Ubuntu-Italic.ttf", [TF_UBUNTU_BI] = "Ubuntu-BoldItalic.ttf",
    [TF_FIRA_R] = "FiraSans-Regular.ttf", [TF_FIRA_B] = "FiraSans-Bold.ttf",
    [TF_FIRA_I] = "FiraSans-Italic.ttf", [TF_FIRA_BI] = "FiraSans-BoldItalic.ttf",
    [TF_SPACEMONO_R] = "SpaceMono-Regular.ttf", [TF_SPACEMONO_B] = "SpaceMono-Bold.ttf",
    [TF_SPACEMONO_I] = "SpaceMono-Italic.ttf", [TF_SPACEMONO_BI] = "SpaceMono-BoldItalic.ttf",
};

typedef struct { const char *name; uint8_t faces[4]; } font_family_def_t;
static const font_family_def_t font_families[] = {
    { "Liberation Sans", { TF_REGULAR, TF_BOLD, TF_ITALIC, TF_BOLD_ITALIC } },
    { "Liberation Serif", { TF_SERIF, TF_SERIF_BOLD, TF_SERIF_ITALIC, TF_SERIF_BOLD_ITALIC } },
    { "Liberation Mono", { TF_MONO, TF_MONO_BOLD, TF_MONO_ITALIC, TF_MONO_BOLD_ITALIC } },
    { "Lato", { TF_LATO_R, TF_LATO_B, TF_LATO_I, TF_LATO_BI } },
    { "PT Sans", { TF_PTSANS_R, TF_PTSANS_B, TF_PTSANS_I, TF_PTSANS_BI } },
    { "PT Serif", { TF_PTSERIF_R, TF_PTSERIF_B, TF_PTSERIF_I, TF_PTSERIF_BI } },
    { "Crimson Text", { TF_CRIMSON_R, TF_CRIMSON_B, TF_CRIMSON_I, TF_CRIMSON_BI } },
    { "IBM Plex Mono", { TF_IBMPLEXMONO_R, TF_IBMPLEXMONO_B, TF_IBMPLEXMONO_I, TF_IBMPLEXMONO_BI } },
    { "Comic Neue", { TF_COMIC_R, TF_COMIC_B, TF_COMIC_I, TF_COMIC_BI } },
    { "Courier Prime", { TF_COURIERPRIME_R, TF_COURIERPRIME_B, TF_COURIERPRIME_I, TF_COURIERPRIME_BI } },
    { "Atkinson Hyperlegible", { TF_ATKINSON_R, TF_ATKINSON_B, TF_ATKINSON_I, TF_ATKINSON_BI } },
    { "Ubuntu", { TF_UBUNTU_R, TF_UBUNTU_B, TF_UBUNTU_I, TF_UBUNTU_BI } },
    { "Fira Sans", { TF_FIRA_R, TF_FIRA_B, TF_FIRA_I, TF_FIRA_BI } },
    { "Space Mono", { TF_SPACEMONO_R, TF_SPACEMONO_B, TF_SPACEMONO_I, TF_SPACEMONO_BI } },
};
#define FONT_FAMILY_COUNT ((int)ARRAY_LEN(font_families))
int font_family_count(void) { return FONT_FAMILY_COUNT; }
const char *font_family_name(int family) {
    if (family < 0 || family >= FONT_FAMILY_COUNT) return "";
    return font_families[family].name;
}
int font_family_index(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < FONT_FAMILY_COUNT; i++) if (!strcasecmp(name, font_families[i].name)) return i;
    return -1;
}

typedef struct { uint8_t face, px; } font_spec_t;
static font_spec_t font_specs[FONT_ALL + FONT_DYN_MAX] = {
    [FONT_UI]         = { TF_REGULAR, 12 },
    [FONT_UI_BOLD]    = { TF_BOLD, 12 },
    [FONT_TITLE]      = { TF_BOLD, 13 },
    [FONT_LARGE]      = { TF_REGULAR, 18 },
    [FONT_LARGE_BOLD] = { TF_BOLD, 18 },
    [FONT_HUGE]       = { TF_BOLD, 30 },
    [FONT_START]      = { TF_BOLD_ITALIC, 17 },
    [FONT_MONO]       = { TF_MONO, 13 },
    [FONT_SMALL]      = { TF_REGULAR, 10 },
    [FONT_XL]         = { TF_REGULAR, 24 },
    [FONT_LOGO]       = { TF_BOLD, 46 },
    [FONT_WEB]        = { TF_REGULAR, 14 },
    [FONT_WEB_B]      = { TF_BOLD, 14 },
    [FONT_WEB_I]      = { TF_ITALIC, 14 },
    [FONT_WEB_BI]     = { TF_BOLD_ITALIC, 14 },
    [FONT_H1]         = { TF_BOLD, 28 },
    [FONT_H2]         = { TF_BOLD, 22 },
    [FONT_H3]         = { TF_BOLD, 17 },
    [FONT_WEB_SMALL]  = { TF_REGULAR, 12 },
    [FONT_DISPLAY_BI] = { TF_BOLD_ITALIC, 30 },
    [FONT_DISPLAY]    = { TF_REGULAR, 40 },
};

static ttf_face_t *ttf_face[TF_FACE_COUNT];
static uint8_t *ttf_bytes[TF_FACE_COUNT];   /* a copy ttf_face points into (NULL when the file is pinned) */
static uint8_t ttf_tries[TF_FACE_COUNT];
static uint32_t ttf_retry[TF_FACE_COUNT];
static void shape_cache_clear(void);

static void *ttf_mem_alloc(void *user, size_t n) { (void)user; return kmalloc(n); }
static void ttf_mem_free(void *user, void *p) { (void)user; kfree(p); }

/* Load a face on first use. Before the initrd has been unpacked the lookup
 * fails, and the caller draws with the bitmaps; the attempt is retried a few
 * times a second for the first eight seconds. */
static ttf_face_t *ttf_get(int which) {
    if (which < 0 || which >= TF_FACE_COUNT) return NULL;
    if (ttf_face[which]) return ttf_face[which];
    if (ttf_tries[which] >= 32) return NULL;
    if (!vfs_root('C')) return NULL;
    if ((int32_t)(timer_ticks() - ttf_retry[which]) < 0) return NULL;
    ttf_tries[which]++;
    ttf_retry[which] = timer_ticks() + 250;
    char path[128];
    snprintf(path, sizeof path, "C:\\WRLD\\Fonts\\%s", ttf_files[which]);
    vnode_t *n = vfs_resolve(path, NULL);
    if (!n || n->dir || !n->data || n->size < 12) return NULL;
    /* The face keeps pointers into the file: pin its contents (no copy; a later write to the
     * file gives the file a new buffer and leaves this one to the face), or copy them if the
     * pin table is full. */
    uint32_t size = n->size;
    uint8_t *copy = NULL;
    const uint8_t *bytes = vfs_pin(n);
    if (!bytes) {
        if (!(copy = kmalloc(size))) return NULL;
        memcpy(copy, n->data, size);
        bytes = copy;
    }
    ttf_face_t *f = ttf_open(bytes, size, ttf_mem_alloc, ttf_mem_free, NULL);
    if (!f) { kfree(copy); return NULL; }
    ttf_face[which] = f;
    ttf_bytes[which] = copy;
    shape_cache_clear();                         /* results without this face are stale */
    klog("gfx: %s loaded (%u bytes)", path, (unsigned)n->size);
    return f;
}
static ttf_face_t *font_face(int font) {
    if (font < 0 || font >= FONT_ALL + dyn_n) return NULL;
    return ttf_get(font_specs[font].face);
}
/* a font made on demand gets its line metrics from its TrueType face, and the bitmap
 * glyphs of the nearest built-in size for the moments before the face is loaded */
static void dyn_metrics(int i) {
    font_spec_t *sp = &font_specs[FONT_ALL + i];
    font_t *d = &dyn_fonts[i];
    int fb = sp->px >= 26 ? FONT_HUGE : sp->px >= 16 ? FONT_LARGE : sp->px <= 10 ? FONT_SMALL : FONT_UI;
    *d = fonts[fb];
    ttf_face_t *f = ttf_get(sp->face);
    if (f) {
        int upem = ttf_units_per_em(f);
        int asc = (ttf_ascender(f) * sp->px + upem - 1) / upem, desc = (-ttf_descender(f) * sp->px + upem - 1) / upem;
        d->ascent = asc; d->descent = desc; d->height = asc + desc;
        dyn_ok[i] = true;
    }                                                       /* else: try again next time */
}
int font_sized(int family, int px, bool bold, bool italic) {
    if (px < 6) px = 6;
    if (px > 160) px = 160;
    if (family < 0 || family >= FONT_FAMILY_COUNT) family = 0;
    uint8_t face = font_families[family].faces[(bold ? 1 : 0) | (italic ? 2 : 0)];
    for (int i = 0; i < dyn_n; i++) if (font_specs[FONT_ALL + i].face == face && font_specs[FONT_ALL + i].px == px) return FONT_ALL + i;
    if (dyn_n >= FONT_DYN_MAX) {                            /* full: the nearest size of that face */
        int best = FONT_UI, bd = 1 << 30;
        for (int i = 0; i < dyn_n; i++) if (font_specs[FONT_ALL + i].face == face) { int dd = font_specs[FONT_ALL + i].px - px; if (dd < 0) dd = -dd; if (dd < bd) { bd = dd; best = FONT_ALL + i; } }
        return best;
    }
    if (!fonts_loaded) fonts_load();
    int i = dyn_n;
    font_specs[FONT_ALL + i].face = face; font_specs[FONT_ALL + i].px = (uint8_t)px;
    dyn_n++;
    dyn_metrics(i);
    return FONT_ALL + i;
}

static int scale_units(int units, int px, int upem) {
    if (upem <= 0) return 0;
    int64_t v = (int64_t)units * px;
    if (v >= 0) return (int)((v + upem / 2) / upem);
    return -(int)((-v + upem / 2) / upem);
}
static int face_advance(ttf_face_t *f, int gid, int px) {
    return scale_units(ttf_advance(f, gid), px, ttf_units_per_em(f));
}

/* one UTF-8 character, or one Latin-1 byte when the sequence is not valid */
static uint32_t utf8_next(const uint8_t **pp, const uint8_t *end) {
    const uint8_t *p = *pp;
    uint8_t c = *p;
    if (c < 0x80) { *pp = p + 1; return c; }
    int n;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 2; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 3; }
    else { *pp = p + 1; return c; }
    if (p + n >= end) { *pp = p + 1; return c; }
    for (int i = 1; i <= n; i++) {
        if ((p[i] & 0xC0) != 0x80) { *pp = p + 1; return c; }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) ||
        (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) { *pp = p + 1; return c; }
    *pp = p + n + 1;
    return cp;
}
static int char_len(const char *s, const char *end) {
    const uint8_t *p = (const uint8_t *)s, *q = p;
    (void)utf8_next(&q, (const uint8_t *)end);
    return (int)(q - p);
}

/* Glyph cache: direct-mapped, keyed by font, face and glyph index (the font
 * decides the size, the face decides which font file). 4096 entries are about
 * 100 KiB of headers plus the coverage bitmaps, and avoid rasterising the same
 * letter every frame. */
#define GLYPH_CACHE 4096
typedef struct {
    uint16_t gid, font;
    uint8_t used, face;
    int16_t w, h, xoff, yoff, adv;
    uint8_t *cov;
} gcache_t;
static gcache_t gcache[GLYPH_CACHE];

static gcache_t *gcache_get(int font, int face, ttf_face_t *f, int px, int gid) {
    uint32_t h = (uint32_t)gid * 2654435761u ^ (uint32_t)font * 2246822519u ^
                 (uint32_t)(face + 1) * 1402946738u;
    h ^= h >> 15;
    gcache_t *e = &gcache[(h >> 4) & (GLYPH_CACHE - 1)];
    if (e->used && e->font == font && e->face == face && e->gid == (uint16_t)gid) return e;
    ttf_glyph_t g;
    if (ttf_render(f, gid, px, 0, &g) != 0) return NULL;
    if (e->cov) kfree(e->cov);
    e->cov = g.coverage;
    e->w = (int16_t)g.width; e->h = (int16_t)g.height;
    e->xoff = (int16_t)g.xoff; e->yoff = (int16_t)g.yoff;
    e->adv = (int16_t)g.advance;
    e->gid = (uint16_t)gid;
    e->font = (uint16_t)font;
    e->face = (uint8_t)face;
    e->used = 1;
    return e;
}

/* The readable length of a string: at most n bytes, and never past the
 * terminator. Callers sometimes pass a one-byte buffer (a single character),
 * so this must not call strlen on it. */
static size_t text_span(const char *s, int n) {
    if (n < 0) return strlen(s);
    size_t len = 0;
    while (len < (size_t)n && s[len]) len++;
    return len;
}
/* ---------------- shaped lines ----------------
 *
 * Text is decoded once, given bidi levels, cut into runs of one script,
 * direction and face (the Arabic fallback joins in here), and each run is
 * shaped by the font. Runs are then put in visual order and the glyphs of a
 * right-to-left run are laid out from the right. The result is cached: the
 * desktop and the browser draw the same labels every frame. */

typedef struct {
    uint16_t gid;
    uint8_t face;
    int16_t adv;
    int16_t x, y;             /* from the start of the line; y grows upwards */
} pplaced_t;

typedef struct {
    int start, len, level;
    uint8_t face;
    uint32_t script;
    ttf_shaped_t *sh;
    int n, width;
} srun_t;

#define SHAPE_CACHE  160
#define SHAPE_BUDGET 32768
typedef struct {
    uint64_t hash;
    int font, n, count, width;
    pplaced_t *g;
} scache_t;
static scache_t scache[SHAPE_CACHE];
static int scache_glyphs;
static pplaced_t empty_place;

static void shape_cache_clear(void)
{
    for (int i = 0; i < SHAPE_CACHE; i++) {
        if (scache[i].g) kfree(scache[i].g);
        memset(&scache[i], 0, sizeof scache[i]);
    }
    scache_glyphs = 0;
}

static uint64_t shape_hash(int font, const char *s, int n)
{
    uint64_t h = 1469598103934665603ull ^ (uint64_t)(uint32_t)font;
    for (int i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 1099511628211ull; }
    return h;
}

/* The face that has a glyph for `cp`: the font's own face, then the Arabic
 * fallback, then whatever the previous character used (marks and punctuation
 * inside a run). */
static int face_for_cp(int font, uint32_t cp, int prev)
{
    if (text_script(cp) == 0 && prev >= 0 && ttf_face[prev] &&
        ttf_glyph_index(ttf_face[prev], cp))
        return prev;
    int primary = font_specs[font].face;
    if (ttf_face[primary] && ttf_glyph_index(ttf_face[primary], cp)) return primary;
    if (ttf_face[TF_ARABIC] && ttf_glyph_index(ttf_face[TF_ARABIC], cp)) return TF_ARABIC;
    if (prev >= 0 && ttf_face[prev] && ttf_glyph_index(ttf_face[prev], cp)) return prev;
    return primary;
}

/* the font, or the Arabic face text falls back to, has a glyph for cp (Character Map) */
bool font_has_char(int font, uint32_t cp) {
    ttf_face_t *f = font_face(font);
    if (!f) return cp >= 0x20 && cp < 0x7F;
    if (ttf_glyph_index(f, cp)) return true;
    ttf_face_t *a = ttf_get(TF_ARABIC);
    return a && ttf_glyph_index(a, cp);
}

static int shape_build_slow(int font, const char *s, int span,
                            pplaced_t **out, int *out_n, int *out_w)
{
    ttf_face_t *primary = font_face(font);
    if (!primary) return 0;
    int px = font_specs[font].px;
    int m = 0;
    for (const uint8_t *p = (const uint8_t *)s, *end = p + span; p < end; ) {
        uint32_t cp = utf8_next(&p, end);
        if (cp == '\t') m += 4;
        else if (cp != 0x00AD && cp != '\n' && cp != '\r') m++;
    }
    if (m <= 0) { *out = NULL; *out_n = 0; *out_w = 0; return 1; }

    uint32_t *cps = kmalloc((size_t)m * sizeof *cps);
    uint8_t *lev = kmalloc((size_t)m);
    uint8_t *fc = kmalloc((size_t)m);
    srun_t *runs = kzalloc((size_t)m * sizeof *runs);
    if (!cps || !lev || !fc || !runs) {
        if (cps) kfree(cps); if (lev) kfree(lev); if (fc) kfree(fc); if (runs) kfree(runs);
        return 0;
    }
    int k = 0;
    for (const uint8_t *p = (const uint8_t *)s, *end = p + span; p < end; ) {
        uint32_t cp = utf8_next(&p, end);
        if (cp == '\t') { cps[k++] = ' '; cps[k++] = ' '; cps[k++] = ' '; cps[k++] = ' '; }
        else if (cp != 0x00AD && cp != '\n' && cp != '\r') cps[k++] = cp;
    }
    m = k;
    int base = text_bidi_base(cps, m);
    text_bidi_levels(cps, m, lev, base);
    for (int i = 0; i < m; i++) if (lev[i] & 1) cps[i] = text_mirror(cps[i]);
    int arabic = 0;
    for (int i = 0; i < m; i++)
        if (text_script(cps[i]) == 0x61726162u) { arabic = 1; break; }
    if (arabic && !ttf_face[TF_ARABIC]) ttf_get(TF_ARABIC);
    int prev = -1;
    for (int i = 0; i < m; i++) { fc[i] = (uint8_t)face_for_cp(font, cps[i], prev); prev = fc[i]; }

    /* runs of one level, script and face */
    int nr = 0;
    for (int i = 0; i < m; ) {
        srun_t *r = &runs[nr++];
        memset(r, 0, sizeof *r);
        r->start = i; r->level = lev[i]; r->face = fc[i];
        r->script = text_script(cps[i]);
        int j = i + 1;
        while (j < m) {
            uint32_t sc = text_script(cps[j]);
            if (lev[j] != r->level || fc[j] != r->face) break;
            if (sc && r->script && r->script != sc) break;
            if (!r->script) r->script = sc;
            j++;
        }
        r->len = j - i;
        int shn = 0;
        r->sh = ttf_shape(ttf_face[r->face], cps + i, r->len, r->script, r->level & 1, &shn);
        r->n = r->sh ? shn : 0;
        int w = 0;
        for (int q = 0; q < r->n; q++)
            w += scale_units(r->sh[q].advance, px, ttf_units_per_em(ttf_face[r->face]));
        r->width = w;
        i = j;
    }

    /* UAX #9 L2: reverse runs from the highest level down to the lowest odd */
    int maxlev = 0, minodd = 99, total = 0;
    for (int i = 0; i < nr; i++) {
        if (runs[i].level > maxlev) maxlev = runs[i].level;
        if ((runs[i].level & 1) && runs[i].level < minodd) minodd = runs[i].level;
        total += runs[i].n;
    }
    for (int l = maxlev; l >= minodd && l > 0; l--) {
        for (int i = 0; i < nr; ) {
            if (runs[i].level < l) { i++; continue; }
            int a = i;
            while (i < nr && runs[i].level >= l) i++;
            for (int x = a, y = i - 1; x < y; x++, y--) {
                srun_t t = runs[x]; runs[x] = runs[y]; runs[y] = t;
            }
        }
    }

    pplaced_t *g = total ? kmalloc((size_t)total * sizeof *g) : NULL;
    if (total && (!g || !runs)) {
        for (int i = 0; i < nr; i++) if (runs[i].sh) ttf_shape_free(ttf_face[runs[i].face], runs[i].sh);
        kfree(cps); kfree(lev); kfree(fc); kfree(runs);
        return 0;
    }
    int at = 0, pen = 0;
    for (int i = 0; i < nr; i++) {
        srun_t *r = &runs[i];
        int cum = 0;
        for (int q = 0; q < r->n; q++) {
            int adv = scale_units(r->sh[q].advance, px, ttf_units_per_em(ttf_face[r->face]));
            int xo = scale_units(r->sh[q].x_offset, px, ttf_units_per_em(ttf_face[r->face]));
            int yo = scale_units(r->sh[q].y_offset, px, ttf_units_per_em(ttf_face[r->face]));
            pplaced_t *p = &g[at++];
            p->gid = (uint16_t)r->sh[q].gid;
            p->face = r->face;
            p->adv = (int16_t)adv;
            p->x = (int16_t)((r->level & 1) ? pen + r->width - cum - adv + xo : pen + cum + xo);
            p->y = (int16_t)yo;
            cum += adv;
        }
        pen += r->width;
        if (r->sh) ttf_shape_free(ttf_face[r->face], r->sh);
    }
    kfree(cps); kfree(lev); kfree(fc); kfree(runs);
    *out = g; *out_n = total; *out_w = pen;
    return 1;
}

static pplaced_t *shape_get(int font, const char *s, int n, int *count, int *width)
{
    int span = (int)text_span(s, n);
    *count = 0; *width = 0;
    if (!span) return &empty_place;
    if (!font_face(font)) return NULL;
    uint64_t h = shape_hash(font, s, span);
    scache_t *e = &scache[(h >> 7) % SHAPE_CACHE];
    if (e->g && e->hash == h && e->font == font && e->n == span) {
        *count = e->count; *width = e->width;
        return e->g;
    }
    pplaced_t *g; int cnt, w;
    if (!shape_build_slow(font, s, span, &g, &cnt, &w)) return NULL;
    if (!g) return &empty_place;
    if (e->g) { scache_glyphs -= e->count; kfree(e->g); }
    if (scache_glyphs + cnt > SHAPE_BUDGET) shape_cache_clear();
    e->g = g; e->count = cnt; e->width = w;
    e->font = font; e->n = span; e->hash = h;
    scache_glyphs += cnt;
    *count = cnt; *width = w;
    return g;
}

static int ttf_width(int font, const char *s, int n) {
    int count, w;
    if (!shape_get(font, s, n, &count, &w)) return -1;
    return w;
}
static int ttf_draw(canvas_t *c, int font, int x, int y, const char *s, int n, uint32_t col) {
    int count, w;
    pplaced_t *g = shape_get(font, s, n, &count, &w);
    if (!g) return -1;
    int px = font_specs[font].px;
    int base = y + F(font)->ascent;
    for (int i = 0; i < count; i++) {
        ttf_face_t *f = ttf_face[g[i].face];
        if (!f) continue;
        gcache_t *gc = gcache_get(font, g[i].face, f, px, g[i].gid);
        if (!gc) continue;
        int gx = x + g[i].x + gc->xoff;
        int gy = base - g[i].y + gc->yoff;
        if (gc->w > 0 && canvas_clip_hits(c, R(gx, gy, gc->w, gc->h))) {
            for (int j = 0; j < gc->h; j++) {
                const uint8_t *row = gc->cov + j * gc->w;
                for (int k = 0; k < gc->w; k++) {
                    int a = row[k];
                    if (a) blend_pixel(c, gx + k, gy + j, col, a * C_A(col) / 255);
                }
            }
        }
    }
    return w;
}
static int cp_advance(int font, uint32_t cp)
{
    if (cp < 32 || (cp >= 0x7F && cp < 0xA0)) cp = '?';
    int face = face_for_cp(font, cp, -1);
    ttf_face_t *f = ttf_face[face];
    if (!f) return 0;
    return face_advance(f, ttf_glyph_index(f, cp), font_specs[font].px);
}

static int ttf_fit(int font, const char *s, int maxw) {
    if (!font_face(font)) return -1;
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s);
    int w = 0;
    while (p < end) {
        const uint8_t *start = p;
        uint32_t cp = utf8_next(&p, end);
        int a;
        if (cp == 0x00AD) continue;                     /* soft hyphen: invisible */
        if (cp == '\t') a = cp_advance(font, ' ') * 4;
        else a = cp_advance(font, cp);
        if (w + a > maxw) return (int)(start - (const uint8_t *)s);
        w += a;
    }
    return (int)(p - (const uint8_t *)s);
}
/* the advance of one character, for line breaking: no strlen, no kerning */
static int char_width_at(int font, const char *s, int cl) {
    if (!font_face(font)) {
        if (s[0] == '\t') return glyph(F(font), ' ')->adv * 4;
        return glyph(F(font), s[0])->adv;
    }
    const uint8_t *p = (const uint8_t *)s, *end = p + cl;
    uint32_t cp = utf8_next(&p, end);
    if (cp == 0x00AD) return 0;                         /* soft hyphen: invisible */
    if (cp == '\t') return cp_advance(font, ' ') * 4;
    return cp_advance(font, cp);
}

int text_width_n(int font, const char *s, int n) {
    int w = ttf_width(font, s, n);
    if (w >= 0) return w;
    font_t *f = F(font); int bw = 0;
    for (int i = 0; i < n && s[i]; i++) { if (s[i] == '\t') bw += glyph(f, ' ')->adv * 4; else bw += glyph(f, s[i])->adv; }
    return bw;
}
int text_width(int font, const char *s) { return text_width_n(font, s, 0x7FFFFFFF); }
int draw_text_n(canvas_t *c, int font, int x, int y, const char *s, int n, uint32_t col) { if (!c) return 0;
    int w = ttf_draw(c, font, x, y, s, n, col);
    if (w >= 0) return w;
    font_t *f = F(font);
    int base = y + f->ascent, x0 = x;
    for (int i = 0; i < n && s[i]; i++) {
        if (s[i] == '\t') { x += glyph(f, ' ')->adv * 4; continue; }
        const glyph_t *g = glyph(f, s[i]);
        if (g->w) {
            int gx = x + g->xoff, gy = base + g->yoff;
            const uint8_t *bm = f->data + g->off;
            if (canvas_clip_hits(c, R(gx, gy, g->w, g->h))) {
                for (int j = 0; j < g->h; j++)
                    for (int k = 0; k < g->w; k++) {
                        int a = bm[j * g->w + k];
                        if (a) blend_pixel(c, gx + k, gy + j, col, a * C_A(col) / 255);
                    }
            }
        }
        x += g->adv;
    }
    return x - x0;
}
int draw_text(canvas_t *c, int font, int x, int y, const char *s, uint32_t col) { return draw_text_n(c, font, x, y, s, 0x7FFFFFFF, col); }
int text_fit_chars(int font, const char *s, int maxw) {
    int n = ttf_fit(font, s, maxw);
    if (n >= 0) return n;
    font_t *f = F(font); int w = 0, i = 0;
    for (; s[i]; i++) { int a = glyph(f, s[i])->adv; if (w + a > maxw) break; w += a; }
    return i;
}
void draw_text_ellipsis(canvas_t *c, int font, int x, int y, int maxw, const char *s, uint32_t col) { if (!c || maxw <= 0 || !s) return;
    if (text_width(font, s) <= maxw) { draw_text(c, font, x, y, s, col); return; }
    int ew = text_width(font, "...");
    if (ew >= maxw) { draw_text_n(c, font, x, y, s, text_fit_chars(font, s, maxw), col); return; }
    int n = text_fit_chars(font, s, maxw - ew);
    int w = draw_text_n(c, font, x, y, s, n, col);
    draw_text(c, font, x + w, y, "...", col);
}
void draw_text_centered(canvas_t *c, int font, rect_t r, const char *s, uint32_t col) { if (!c) return;
    int w = text_width(font, s);
    draw_text(c, font, r.x + (r.w - w) / 2, r.y + (r.h - font_height(font)) / 2, s, col);
}
static int string_base(const char *s) {
    uint32_t cps[64];
    int n = 0;
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s);
    while (p < end && n < 64) {
        uint32_t cp = utf8_next(&p, end);
        if (cp == '\n') break;
        cps[n++] = cp;
    }
    return text_bidi_base(cps, n);
}
static int wrap_lines(int font, int maxw, const char *s, canvas_t *c, int x, int y, uint32_t col, int gap) {
    int lh = font_height(font) + gap, lines = 0;
    int rtl = string_base(s);
    while (*s) {
        const char *end = s + strlen(s);
        int n = 0, last_space = -1, w = 0;
        while (s + n < end && s[n] != '\n') {
            int cl = char_len(s + n, end);
            int a = char_width_at(font, s + n, cl);
            if (w + a > maxw && n > 0) break;
            if (s[n] == ' ') last_space = n;
            w += a; n += cl;
        }
        int brk = n;
        if (s[n] && s[n] != '\n' && last_space > 0) brk = last_space;
        if (c) {
            int lx = x;
            if (rtl) lx = x + maxw - text_width_n(font, s, brk);
            draw_text_n(c, font, lx, y + lines * lh, s, brk, col);
        }
        lines++;
        s += brk;
        if (*s == ' ' || *s == '\n') s++;
    }
    return lines * lh;
}
int draw_text_wrapped(canvas_t *c, int font, int x, int y, int maxw, const char *s, uint32_t col, int gap) { return wrap_lines(font, maxw, s, c, x, y, col, gap); }
int text_wrapped_height(int font, int maxw, const char *s, int gap) { return wrap_lines(font, maxw, s, NULL, 0, 0, 0, gap); }

/* ---------------- icons ---------------- */
#define ICONSET_MAX 3
static const uint32_t *icon_sets[ICONSET_MAX][ICON_COUNT][3];
static const uint32_t *icon_active[ICON_COUNT][3];
static bool icons_loaded;
int icon_style = ICONSTYLE_AERO, icon_hue = 0, icon_sat = 0;
static int icon_loaded_style = -1;
static uint32_t icon_custom_gen, icon_loaded_custom_gen;
static uint32_t *icon_custom_px[ICON_COUNT][3];
static bool icon_custom_ok[ICON_COUNT];
static const int icon_px[3] = { 48, 32, 16 };
/* the atlas's level to sample from: the smallest one with at least the detail asked for, so a
   24 px icon is reduced from 32 rather than stretched from 16 */
static int icon_lvl(int size) { return size > 32 ? 0 : size > 16 ? 1 : 2; }
static void icons_load_one(const uint8_t *blob, const uint32_t *out[ICON_COUNT][3]) {
    const uint8_t *p = blob;
    uint32_t n = ((const uint32_t *)p)[0], ns = ((const uint32_t *)p)[1]; p += 8;
    for (uint32_t i = 0; i < n && i < ICON_COUNT; i++)
        for (uint32_t s = 0; s < ns; s++) {
            uint32_t sz = *(const uint32_t *)p; p += 4;
            if (s < 3) out[i][s] = (const uint32_t *)p;
            p += sz * sz * 4;
        }
}
static void icons_load(void) {
    icons_load_one(asset_icons, icon_sets[0]);
    icons_load_one(asset_icons_mac, icon_sets[1]);
    icons_load_one(asset_icons_xp, icon_sets[2]);
    icons_loaded = true;
    icon_loaded_style = -1;
}
static uint32_t icon_transform_px(uint32_t p, int hue, int sat) {
    uint32_t a = p & 0xFF000000u;
    if (!a) return 0;
    uint32_t rgb = p & 0xFFFFFFu;
    if (hue) {
        int h, s, v; rgb_to_hsv(rgb, &h, &s, &v);
        if (s >= 12) rgb = hsv_to_rgb(h + hue, s, v) & 0xFFFFFFu;
    }
    if (sat) {
        int r = C_R(rgb), g = C_G(rgb), b = C_B(rgb);
        int y = (r * 77 + g * 150 + b * 29) >> 8, f = 100 + CLAMP(sat, -100, 100);
        r = CLAMP(y + (r - y) * f / 100, 0, 255);
        g = CLAMP(y + (g - y) * f / 100, 0, 255);
        b = CLAMP(y + (b - y) * f / 100, 0, 255);
        rgb = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
    return a | rgb;
}
static void icon_rebuild_active(void) {
    int style = CLAMP(icon_style, 0, ICONSTYLE_XP);
    if (icon_loaded_style == style && icon_loaded_custom_gen == icon_custom_gen) return;
    for (int i = 0; i < ICON_COUNT; i++) for (int l = 0; l < 3; l++)
        icon_active[i][l] = (icon_custom_ok[i] && icon_custom_px[i][l]) ? icon_custom_px[i][l] : icon_sets[style][i][l];
    icon_loaded_style = style; icon_loaded_custom_gen = icon_custom_gen;
}
void icon_style_set(int style, int hue, int sat) {
    if (style == ICONSTYLE_CUSTOM) style = ICONSTYLE_AERO;
    icon_style = CLAMP(style, 0, ICONSTYLE_XP);
    hue %= 360; if (hue < 0) hue += 360;
    icon_hue = hue; icon_sat = CLAMP(sat, -100, 100);
    icon_loaded_style = -1;
}
static void icon_custom_free(int icon) {
    for (int l = 0; l < 3; l++) {
        if (icon_custom_px[icon][l]) { kfree(icon_custom_px[icon][l]); icon_custom_px[icon][l] = NULL; }
    }
    icon_custom_ok[icon] = false;
}
void icon_custom_set_picture(int icon, canvas_t *src) {
    if (icon < 0 || icon >= ICON_COUNT) return;
    icon_custom_free(icon);
    icon_custom_gen++; icon_loaded_style = -1;
    if (!src || src->w < 1 || src->h < 1) return;
    int sw = src->w, sh = src->h, side = MIN(sw, sh), sx0 = (sw - side) / 2, sy0 = (sh - side) / 2;
    for (int l = 0; l < 3; l++) {
        int s = icon_px[l];
        uint32_t *dst = kmalloc((uint32_t)(s * s * 4));
        if (!dst) { icon_custom_free(icon); return; }
        for (int y = 0; y < s; y++) {
            int y0 = sy0 + (int)((int64_t)y * side / s), y1 = sy0 + (int)((int64_t)(y + 1) * side / s);
            if (y1 <= y0) y1 = y0 + 1;
            if (y1 > sh) y1 = sh;
            for (int x = 0; x < s; x++) {
                int x0 = sx0 + (int)((int64_t)x * side / s), x1 = sx0 + (int)((int64_t)(x + 1) * side / s);
                if (x1 <= x0) x1 = x0 + 1;
                if (x1 > sw) x1 = sw;
                unsigned r = 0, g = 0, b = 0, a = 0, n = 0;
                for (int sy = y0; sy < y1; sy++) for (int sx = x0; sx < x1; sx++, n++) {
                    uint32_t p = src->px[sy * src->stride + sx]; int sa = C_A(p);
                    r += C_R(p) * sa; g += C_G(p) * sa; b += C_B(p) * sa; a += sa;
                }
                dst[y * s + x] = a ? RGBA(r / a, g / a, b / a, (a + n / 2) / n) : 0;
            }
        }
        icon_custom_px[icon][l] = dst;
    }
    icon_custom_ok[icon] = true;
}
void icon_custom_clear_icon(int icon) {
    if (icon < 0 || icon >= ICON_COUNT) return;
    icon_custom_free(icon);
    icon_custom_gen++; icon_loaded_style = -1;
}
void icon_custom_clear_all(void) {
    for (int i = 0; i < ICON_COUNT; i++) icon_custom_free(i);
    icon_custom_gen++; icon_loaded_style = -1;
}
bool icon_custom_has_picture(int icon) {
    if (icon < 0 || icon >= ICON_COUNT) return false;
    return icon_custom_ok[icon] && icon_custom_px[icon][0] && icon_custom_px[icon][1] && icon_custom_px[icon][2];
}
const uint32_t *icon_pixels(int icon, int size) {
    if (!icons_loaded) icons_load();
    if (icon < 0 || icon >= ICON_COUNT) icon = ICON_FILE;
    icon_rebuild_active();
    const uint32_t *p = icon_active[icon][icon_lvl(size)];
    return p ? p : icon_sets[0][icon][icon_lvl(size)];
}
static void icon_draw(canvas_t *c, int icon, int size, int x, int y, int alpha, uint32_t tint, int tamt) { if (!c) return;
    const uint32_t *px = icon_pixels(icon, size);
    int base = icon_px[icon_lvl(size)];
    for (int j = 0; j < size; j++) {
        int y0 = j * base / size, y1 = (j + 1) * base / size; if (y1 <= y0) y1 = y0 + 1;
        for (int i = 0; i < size; i++) {
            int x0 = i * base / size, x1 = (i + 1) * base / size; if (x1 <= x0) x1 = x0 + 1;
            uint32_t p;
            if (base == size) p = px[j * base + i];                       /* exact: no resampling */
            else {
                /* the average of every source pixel under this one, weighted by alpha so an edge
                   between a shape and the transparency beside it lands on the right colour */
                unsigned r = 0, g = 0, b = 0, a = 0, n = 0;
                for (int sy = y0; sy < y1; sy++)
                    for (int sx = x0; sx < x1; sx++, n++) {
                        uint32_t s = px[sy * base + sx]; int sa = C_A(s);
                        r += C_R(s) * sa; g += C_G(s) * sa; b += C_B(s) * sa; a += sa;
                    }
                if (!a) continue;
                p = RGBA(r / a, g / a, b / a, (a + n / 2) / n);
            }
            int pa = C_A(p) * alpha / 255;
            if (!pa) continue;
            if (icon_hue || icon_sat) p = icon_transform_px(p, icon_hue, icon_sat);
            if (tamt) p = mix(p, tint, tamt);
            blend_pixel(c, x + i, y + j, p, pa);
        }
    }
}
void draw_icon(canvas_t *c, int icon, int size, int x, int y) { icon_draw(c, icon, size, x, y, 255, 0, 0); }
void draw_icon_alpha(canvas_t *c, int icon, int size, int x, int y, int alpha) { icon_draw(c, icon, size, x, y, alpha, 0, 0); }
void draw_icon_tinted(canvas_t *c, int icon, int size, int x, int y, uint32_t tint, int amt) { icon_draw(c, icon, size, x, y, 255, tint, amt); }

/* ---------------- cursors ---------------- */
typedef struct { int w, h, hx, hy; const char *art; } cursor_t;
static const cursor_t cursors[CURSOR_COUNT] = {
    [CURSOR_ARROW] = { 12, 19, 0, 0,
        "B..........."
        "BB.........."
        "BWB........."
        "BWWB........"
        "BWWWB......."
        "BWWWWB......"
        "BWWWWWB....."
        "BWWWWWWB...."
        "BWWWWWWWB..."
        "BWWWWWWWWB.."
        "BWWWWWWWWWB."
        "BWWWWWWBBBBB"
        "BWWWBWWB...."
        "BWWBBWWB...."
        "BWB..BWWB..."
        "BB...BWWB..."
        "B.....BWWB.."
        "......BWWB.."
        ".......BB..." },
    [CURSOR_IBEAM] = { 7, 16, 3, 8,
        "BBB.BBB" "...B..." "...B..." "...B..." "...B..." "...B..." "...B..." "...B..."
        "...B..." "...B..." "...B..." "...B..." "...B..." "...B..." "...B..." "BBB.BBB" },
    [CURSOR_HAND] = { 16, 18, 5, 0,
        ".....BB........."
        "....BWWB........"
        "....BWWB........"
        "....BWWB........"
        "....BWWBBB......"
        "....BWWBWWBBB..."
        "....BWWBWWBWWBB."
        ".BB.BWWBWWBWWBWB"
        "BWWBBWWWWWWWWBWB"
        "BWWWBWWWWWWWWWWB"
        ".BWWBWWWWWWWWWWB"
        "..BWWWWWWWWWWWWB"
        "..BWWWWWWWWWWWB."
        "...BWWWWWWWWWWB."
        "...BWWWWWWWWWB.."
        "....BWWWWWWWWB.."
        "....BWWWWWWWWB.."
        "....BBBBBBBBBB.." },
    [CURSOR_SIZE_NS] = { 9, 16, 4, 8,
        "....B...." "...BWB..." "..BWWWB.." ".BWWWWWB." "BBBBWBBBB" "...BWB..." "...BWB..." "...BWB..."
        "...BWB..." "...BWB..." "...BWB..." "BBBBWBBBB" ".BWWWWWB." "..BWWWB.." "...BWB..." "....B...." },
    [CURSOR_SIZE_EW] = { 16, 9, 8, 4,
        "....B......B...." "...BB......BB..." "..BWB......BWB.." ".BWWBBBBBBBBWWB." "BWWWWWWWWWWWWWWB"
        ".BWWBBBBBBBBWWB." "..BWB......BWB.." "...BB......BB..." "....B......B...." },
    [CURSOR_SIZE_NWSE] = { 11, 11, 5, 5,
        "BBBBBB....." "BWWWB......" "BWWB......." "BWBWB......" "BB.BWB....." "B...BWB...B"
        ".....BWB.BB" "......BWBWB" ".......BWWB" "......BWWWB" ".....BBBBBB" },
    [CURSOR_SIZE_NESW] = { 11, 11, 5, 5,
        ".....BBBBBB" "......BWWWB" ".......BWWB" "......BWBWB" ".....BWB.BB" "B...BWB...B"
        "BB.BWB....." "BWBWB......" "BWWB......." "BWWWB......" "BBBBBB....." },
    [CURSOR_BUSY] = { 11, 16, 5, 8,
        "BBBBBBBBBBB" "BWWWWWWWWWB" ".BWWWWWWWB." ".BWBWBWBWB." ".BWWBWBWWB." "..BWWBWWB.." "...BWBWB..." "....BWB...."
        "....BWB...." "...BWWWB..." "..BWWBWWB.." ".BWWWBWWWB." ".BWWBWBWWB." ".BWBWBWBWB." "BWWWWWWWWWB" "BBBBBBBBBBB" },
    [CURSOR_MOVE] = { 15, 15, 7, 7,
        ".......B......." "......BWB......" ".....BWWWB....." "....BBBWBBB...." "...B...W...B..." "..BB...W...BB.." ".BWBBBBWBBBBWB."
        "BWWWWWWWWWWWWWB" ".BWBBBBWBBBBWB." "..BB...W...BB.." "...B...W...B..." "....BBBWBBB...." ".....BWWWB....." "......BWB......" ".......B......." },
    [CURSOR_CROSS] = { 15, 15, 7, 7,
        ".......B......." ".......B......." ".......B......." ".......B......." ".......B......." "..............." "..............."
        "BBBBB.....BBBBB" "..............." "..............." ".......B......." ".......B......." ".......B......." ".......B......." ".......B......." },
};

/* ---------- custom cursor sets (Windows .cur files) ----------
 * A set is a folder under C:\WRLD\Cursors.  Files are matched by role:
 * arrow.cur, ibeam.cur, hand.cur, sizens.cur, sizewe.cur, sizenwse.cur,
 * sizenesw.cur, busy.cur, move.cur and cross.cur.  Missing files fall back to
 * the built-in artwork, so a set may contain only the cursors it changes. */
#define CURSOR_DIR "C:\\WRLD\\Cursors"
typedef struct { int w, h, hx, hy; uint32_t *px; } ucur_t;   /* ARGB, A=0 transparent */
static ucur_t ucur[CURSOR_COUNT];
static char active_cursor_set[32];
static char cursor_sets[16][32];
static int cursor_nsets;
static uint32_t cursor_sets_gen = 0xFFFFFFFF;

static void ucur_free(int k) { if (k >= 0 && k < CURSOR_COUNT && ucur[k].px) { kfree(ucur[k].px); ucur[k].px = NULL; } }
static bool load_cur_file(const char *path, ucur_t *out) {
    uint32_t len = 0;
    uint8_t *b = vfs_read_file(path, &len);
    if (!b || len < 6 + 16) { kfree(b); return false; }
    if (*(uint16_t *)(b + 2) != 2) { kfree(b); return false; }        /* type 2 = cursor */
    int count = *(uint16_t *)(b + 4), best = -1, bestarea = 0;
    for (int i = 0; i < count; i++) {
        uint8_t *e = b + 6 + i * 16;
        int w = e[0] ? e[0] : 256, h = e[1] ? e[1] : 256;
        if (w > 64 || h > 64) continue;
        if (w * h > bestarea) { bestarea = w * h; best = i; }
    }
    if (best < 0) { kfree(b); return false; }
    uint8_t *e = b + 6 + best * 16;
    int w = e[0] ? e[0] : 256, h = e[1] ? e[1] : 256;
    int hx = *(uint16_t *)(e + 4), hy = *(uint16_t *)(e + 6);
    uint32_t size = *(uint32_t *)(e + 8), off = *(uint32_t *)(e + 12);
    if (off + 40 > len || size < 40) { kfree(b); return false; }
    uint8_t *d = b + off;
    int bpp = *(uint16_t *)(d + 14), comp = *(uint32_t *)(d + 16), hh = *(int32_t *)(d + 8);
    int xorH = hh / 2;
    if (comp != 0 || (bpp != 32 && bpp != 24) || xorH <= 0) { kfree(b); return false; }
    int xorStride = ((w * bpp / 8 + 3) / 4) * 4;
    int andStride = ((w + 31) / 32) * 4;
    uint32_t pixOff = 40;
    if (off + pixOff + (uint32_t)xorStride * xorH + (uint32_t)andStride * h > len) { kfree(b); return false; }
    uint32_t *px = kmalloc((uint32_t)w * h * 4);
    if (!px) { kfree(b); return false; }
    memset(px, 0, (uint32_t)w * h * 4);
    bool any_alpha = false;
    for (int y = 0; y < h; y++) {
        int sy = h - 1 - y;
        uint8_t *row = d + pixOff + sy * xorStride;
        uint8_t *am = d + pixOff + xorStride * xorH + sy * andStride;
        for (int x = 0; x < w; x++) {
            uint32_t c;
            int a = 255;
            if (bpp == 32) { uint8_t *q = row + x * 4; c = RGB(q[2], q[1], q[0]); a = q[3]; if (a) any_alpha = true; }
            else { uint8_t *q = row + x * 3; c = RGB(q[2], q[1], q[0]); }
            if (am[x >> 3] & (0x80 >> (x & 7))) a = 0;
            px[y * w + x] = a ? (c | ((uint32_t)a << 24)) : 0;
        }
    }
    if (bpp == 32 && !any_alpha) {                 /* no alpha channel: use the AND mask */
        for (int y = 0; y < h; y++) {
            int sy = h - 1 - y;
            uint8_t *am = d + pixOff + xorStride * xorH + sy * andStride;
            for (int x = 0; x < w; x++) {
                uint32_t c = px[y * w + x] & 0xFFFFFF;
                px[y * w + x] = (am[x >> 3] & (0x80 >> (x & 7))) ? 0 : (0xFF000000u | c);
            }
        }
    }
    out->w = w; out->h = h;
    out->hx = CLAMP(hx, 0, w - 1); out->hy = CLAMP(hy, 0, h - 1);
    out->px = px;
    kfree(b);
    return true;
}
static void cursor_sets_scan(void) {
    if (cursor_sets_gen == vfs_generation) return;
    cursor_sets_gen = vfs_generation;
    cursor_nsets = 0;
    strlcpy(cursor_sets[cursor_nsets++], "Default", sizeof cursor_sets[0]);
    vnode_t *d = vfs_resolve(CURSOR_DIR, NULL);
    if (d && d->dir) {
        vfs_sort_children(d);
        for (vnode_t *n = d->child; n && cursor_nsets < 16; n = n->next)
            if (n->dir && strcasecmp(n->name, "Default"))
                strlcpy(cursor_sets[cursor_nsets++], n->name, sizeof cursor_sets[0]);
    }
}
int cursor_set_count(void) { cursor_sets_scan(); return cursor_nsets; }
const char *cursor_set_name(int i) { cursor_sets_scan(); return i >= 0 && i < cursor_nsets ? cursor_sets[i] : "Default"; }
const char *cursor_set_active(void) { return active_cursor_set[0] ? active_cursor_set : "Default"; }
int cursor_set_current(void) {
    cursor_sets_scan();
    for (int i = 1; i < cursor_nsets; i++) if (!strcasecmp(cursor_sets[i], active_cursor_set)) return i;
    return 0;
}
bool cursor_set_load(const char *name) {
    for (int k = 0; k < CURSOR_COUNT; k++) ucur_free(k);
    strlcpy(active_cursor_set, name && *name && strcasecmp(name, "Default") ? name : "", sizeof active_cursor_set);
    if (!active_cursor_set[0]) return true;
    static const char *files[CURSOR_COUNT] = { "arrow", "ibeam", "hand", "sizens", "sizewe", "sizenwse", "sizenesw", "busy", "move", "cross" };
    for (int k = 0; k < CURSOR_COUNT; k++) {
        char path[160];
        snprintf(path, sizeof path, CURSOR_DIR "\\%s\\%s.cur", active_cursor_set, files[k]);
        if (!load_cur_file(path, &ucur[k])) {
            ucur[k].px = NULL; ucur[k].w = ucur[k].h = 0;
        }
    }
    klog("cursor: set \"%s\" loaded", active_cursor_set);
    return true;
}
static void cursor_metrics(int kind, int *w, int *h, int *hx, int *hy) {
    if (kind >= 0 && kind < CURSOR_COUNT && ucur[kind].px) {
        *w = ucur[kind].w; *h = ucur[kind].h; *hx = ucur[kind].hx; *hy = ucur[kind].hy;
    } else {
        const cursor_t *cu = &cursors[kind];
        *w = cu->w; *h = cu->h; *hx = cu->hx; *hy = cu->hy;
    }
}

/* Compose the cursor in RAM for sequential, format-correct device transfers.
 * The canonical desktop is restored afterwards; no framebuffer reads occur. */
static void fb_store(int x, int y, uint32_t col) {
    screen.px[(size_t)y * screen.stride + x] = col | 0xFF000000u;
}
static void fb_draw_cursor(int kind, int mx, int my) {
    if (kind == CURSOR_NONE) return;
    int w, h, hx, hy; cursor_metrics(kind, &w, &h, &hx, &hy);
    int ox = mx - hx, oy = my - hy;
    if (kind >= 0 && kind < CURSOR_COUNT && ucur[kind].px) {
        const uint32_t *px = ucur[kind].px;
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) {
                uint32_t p = px[j * w + i];
                int a = p >> 24;
                int x = ox + i, y = oy + j;
                if (!a || x < 0 || y < 0 || x >= SCREEN_W || y >= SCREEN_H) continue;
                uint32_t fg = p & 0xFFFFFF;
                fb_store(x, y, a == 255 ? fg : mix(screen.px[y * SCREEN_W + x], fg, a));
            }
    } else {
        const cursor_t *cu = &cursors[kind];
        for (int j = 0; j < cu->h; j++)
            for (int i = 0; i < cu->w; i++) {
                char ch = cu->art[j * cu->w + i];
                int x = ox + i, y = oy + j;
                if (ch == '.' || x < 0 || y < 0 || x >= SCREEN_W || y >= SCREEN_H) continue;
                uint32_t col = ch == 'B' ? 0 : 0xFFFFFF;
                if (kind == CURSOR_IBEAM || kind == CURSOR_CROSS) col = (screen.px[y * SCREEN_W + x] ^ 0xFFFFFF) & 0xFFFFFF;
                fb_store(x, y, col);
            }
    }
}
static uint32_t cursor_saved[64 * 64];
static int cursor_kind(int kind) { return kind == CURSOR_NONE ? kind : kind < 0 || kind >= CURSOR_COUNT ? CURSOR_ARROW : kind; }
static rect_t cursor_rect(int kind, int x, int y) {
    if (kind == CURSOR_NONE) return R(x, y, 0, 0);
    if (kind < 0 || kind >= CURSOR_COUNT) kind = CURSOR_ARROW;
    int w, h, hx, hy; cursor_metrics(kind, &w, &h, &hx, &hy);
    return rect_intersect(R(x - hx, y - hy, w, h), R(0, 0, SCREEN_W, SCREEN_H));
}
static void cursor_save(rect_t r, bool restore) {
    if (r.w <= 0 || r.h <= 0) return;
    for (int j = 0; j < r.h; j++) {
        uint32_t *p = screen.px + (size_t)(r.y + j) * screen.stride + r.x;
        if (restore) memcpy(p, cursor_saved + j * 64, r.w * 4);
        else memcpy(cursor_saved + j * 64, p, r.w * 4);
    }
}
static void display_rect(rect_t r) {
    if (r.w > 0 && r.h > 0) basicfb_write(&display, r.x, r.y, r.w, r.h,
        screen.px + (size_t)r.y * screen.stride + r.x, screen.stride);
}
void gfx_present(int kind, int mx, int my) {
    kind = cursor_kind(kind);
    rect_t r = cursor_rect(kind, mx, my); cursor_save(r, false);
    fb_draw_cursor(kind, mx, my);
    basicfb_present(&display, screen.px, screen.stride);
    cursor_save(r, true);
    cur_x = mx; cur_y = my; cur_kind = kind;
}
void gfx_present_region(int kind, int mx, int my, rect_t r) {
    kind = cursor_kind(kind);
    if (!display.have_frame) { gfx_present(kind, mx, my); return; }
    rect_t c = cursor_rect(kind, mx, my), old = cursor_rect(cur_kind, cur_x, cur_y);
    /* the region, and where the cursor was and is (a hidden one has no area) */
    int x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
    rect_t ex[2] = { c, old };
    for (int i = 0; i < 2; i++) if (ex[i].w > 0 && ex[i].h > 0) {
        x0 = MIN(x0, ex[i].x); y0 = MIN(y0, ex[i].y); x1 = MAX(x1, ex[i].x + ex[i].w); y1 = MAX(y1, ex[i].y + ex[i].h);
    }
    cursor_save(c, false);
    fb_draw_cursor(kind, mx, my);
    basicfb_present_region(&display, screen.px, screen.stride, x0, y0, x1 - x0, y1 - y0);
    cursor_save(c, true);
    cur_x = mx; cur_y = my; cur_kind = kind;
}
void gfx_move_cursor(int kind, int mx, int my) {
    kind = cursor_kind(kind);
    if (mx == cur_x && my == cur_y && kind == cur_kind) return;
    if (!display.have_frame) { gfx_present(kind, mx, my); return; }
    rect_t old = cursor_rect(cur_kind, cur_x, cur_y), r = cursor_rect(kind, mx, my);
    cursor_save(r, false);
    fb_draw_cursor(kind, mx, my);
    display_rect(old); display_rect(r);
    cursor_save(r, true);
    cur_x = mx; cur_y = my; cur_kind = kind;
}
void gfx_emergency_present(canvas_t *c, int x, int y) {
    basicfb_t emergency = display; emergency.shadow = NULL; emergency.streaming = false;
    basicfb_invalidate(&display);
    basicfb_write(&emergency, x, y, c->w, c->h, c->px, c->stride);
}
void gfx_display_diagnostics(char *out, size_t n) {
    snprintf(out, n, "Firmware framebuffer: %llx, mapped %llx\nRGB masks: R%u:%u G%u:%u B%u:%u, pitch %u\nScanout: %ux%u; desktop: %ux%u%s\nCache: %s; copies: %s\nDamage history: %u KiB; last present: %llu bytes in %u regions\nTotal presents: %llu; framebuffer bytes written: %llu\n",
        (unsigned long long)fb_info.physical, (unsigned long long)fb_info.addr, fb_info.red_pos, fb_info.red_bits, fb_info.green_pos, fb_info.green_bits,
        fb_info.blue_pos, fb_info.blue_bits, fb_info.pitch,
        fb_info.out_width ? fb_info.out_width : fb_info.width, fb_info.out_height ? fb_info.out_height : fb_info.height,
        fb_info.width, fb_info.height, fb_info.out_width ? " (software scaled)" : " (native)",
        fb_info.write_combining ? "PAT write-combining (PA1)" : "uncached",
        display.streaming ? "SSE2 streaming" : "native word / pixel packing", (uint32_t)(display_shadow_size / 1024),
        (unsigned long long)display.bytes_last, display.regions_last, (unsigned long long)display.frames, (unsigned long long)display.bytes_written);
}

/* ---------------- THE WRLD OS globe + wordmark ---------------- */
extern const uint8_t asset_globe[];
typedef struct { int size; const uint32_t *lut, *ov; } globe_size_t;
static const uint16_t *globe_tex;
static int globe_tw, globe_th, globe_n;
static globe_size_t globe_sizes[4];
static void globe_load(void) {
    const uint32_t *h = (const uint32_t *)asset_globe;
    if (h[0] != 0x31424C47) return;     /* "GLB1" */
    globe_tw = h[1]; globe_th = h[2]; globe_n = MIN((int)h[3], 4);
    globe_tex = (const uint16_t *)(h + 4);
    const uint32_t *p = (const uint32_t *)(globe_tex + globe_tw * globe_th);
    for (int i = 0; i < globe_n; i++) {
        int s = *p++;
        globe_sizes[i].size = s; globe_sizes[i].lut = p; p += s * s;
        globe_sizes[i].ov = p; p += s * s;
    }
}
void draw_globe(canvas_t *c, int x, int y, int size, int rot) { if (!c) return;
    if (!globe_tex) globe_load();
    if (!globe_n) { draw_icon(c, ICON_LOGO, 48, x, y); return; }
    globe_size_t *g = &globe_sizes[0];
    for (int i = 0; i < globe_n; i++) if (globe_sizes[i].size <= size) { g = &globe_sizes[i]; break; }
    int S = g->size, tw = globe_tw;
    rot = ((rot % tw) + tw) % tw;
    for (int j = 0; j < S; j++) {
        int py = y + j;
        if (py < c->clip.y || py >= c->clip.y + c->clip.h) continue;
        for (int i = 0; i < S; i++) {
            int px = x + i;
            if (px < c->clip.x || px >= c->clip.x + c->clip.w) continue;
            if (c->clip_rgn && c->clip_rgn_n > 0 && !canvas_in_clip(c, px, py)) continue;
            uint32_t e = g->lut[j * S + i], ov = g->ov[j * S + i];
            uint32_t *d = &c->px[py * c->stride + px];
            int a = (e >> 25) * 2 + ((e >> 25) >> 6);
            if (a) {
                int col = ((e & 511) + rot) % tw, row = (e >> 9) & 255, sh = ((e >> 17) & 255) * 276 >> 8;
                uint16_t t = globe_tex[row * tw + col];
                int r = ((t >> 11) << 3) * sh >> 8, gg = (((t >> 5) & 63) << 2) * sh >> 8, b = ((t & 31) << 3) * sh >> 8;
                uint32_t p = RGB(MIN(r, 255), MIN(gg, 255), MIN(b, 255));
                *d = a >= 255 ? p : mix(*d, p, a);
            }
            int oa = ov >> 24;
            if (oa) *d = mix(*d, ov | 0xFF000000, oa);
        }
    }
}
static const struct { int f_the, f_wrld, f_os, the_space, gap; } wm_styles[3] = {
    { FONT_UI_BOLD, FONT_LOGO, FONT_HUGE, 5, 8 },
    { FONT_SMALL, FONT_HUGE, FONT_LARGE_BOLD, 3, 5 },
    { FONT_SMALL, FONT_LARGE_BOLD, FONT_UI_BOLD, 2, 3 },
};
static int spaced_width(int f, const char *s, int sp) { int w = 0; for (; *s; s++) { char b[2] = { *s, 0 }; w += text_width(f, b) + sp; } return w - sp; }
int wordmark_width(int st) { return text_width(wm_styles[st].f_wrld, "WRLD") + wm_styles[st].gap + text_width(wm_styles[st].f_os, "OS"); }
int draw_wordmark(canvas_t *c, int x, int y, int st, uint32_t col) { if (!c) return 0;
    int fw = wm_styles[st].f_wrld, fo = wm_styles[st].f_os, ft = wm_styles[st].f_the;
    int th = font_height(ft);
    /* "THE" letter-spaced over the left part of WRLD */
    int sx = x + 2;
    for (const char *s = "THE"; *s; s++) { char b[2] = { *s, 0 }; draw_text(c, ft, sx, y, b, mix(col, HEX(0x808080), 70)); sx += text_width(ft, b) + wm_styles[st].the_space; }
    (void)spaced_width;
    int wy = y + th - font_height(fw) / 7;
    draw_text(c, fw, x, wy, "WRLD", col);
    int ww = text_width(fw, "WRLD");
    int oy = wy + font_ascent(fw) - font_ascent(fo);
    draw_text(c, fo, x + ww + wm_styles[st].gap, oy, "OS", HEX(0xF08A24));
    return wordmark_width(st);
}

/* ---------------- blur (used for glass) ----------------
 * Box blur of a rectangle. Reads pixels up to `rad` outside the rectangle (so
 * strips blur smoothly into their surroundings) but only writes inside it. */
static uint32_t *blur_tmp; static int blur_cap;
void gfx_cache_clear(void)
{
    for (int i = 0; i < GLYPH_CACHE; i++) {
        if (gcache[i].cov) kfree(gcache[i].cov);
        memset(&gcache[i], 0, sizeof gcache[i]);
    }
    shape_cache_clear();
    if (blur_tmp) { kfree(blur_tmp); blur_tmp = NULL; blur_cap = 0; }
}
void blur_rect(canvas_t *c, int x, int y, int w, int h, int rad) { if (!c) return;
    rect_t cl = c->clip;
    int x0 = MAX(x, cl.x), y0 = MAX(y, cl.y), x1 = MIN(x + w, cl.x + cl.w), y1 = MIN(y + h, cl.y + cl.h);
    if (rad <= 0 || x1 <= x0 || y1 <= y0) return;
    w = x1 - x0; h = y1 - y0;
    int ey0 = MAX(0, y0 - rad), ey1 = MIN(c->h, y1 + rad), eh = ey1 - ey0;
    uint32_t *tmp = blur_tmp; int cap = blur_cap;
    if (w * eh > cap) { kfree(tmp); cap = w * eh; tmp = kmalloc(cap * 4); blur_tmp = tmp; blur_cap = cap; }
    /* Box-average without an integer divide per channel and pixel: the window
     * width is fixed (2*rad+1), so one fixed-point reciprocal covers both
     * passes. 255*(2^20) keeps the 32-bit product bounded. */
    uint32_t avg_mul = (1u << 20) / (uint32_t)(2 * rad + 1);
    /* horizontal pass into tmp (rows ey0..ey1, columns x0..x1) */
    for (int yy = ey0; yy < ey1; yy++) {
        const uint32_t *row = c->px + yy * c->stride;
        uint32_t r = 0, g = 0, b = 0;
        for (int k = x0 - rad; k <= x0 + rad; k++) { int kk = CLAMP(k, 0, c->w - 1); uint32_t p = row[kk]; r += C_R(p); g += C_G(p); b += C_B(p); }
        uint32_t *out = tmp + (yy - ey0) * w;
        for (int xx = x0; xx < x1; xx++) {
            out[xx - x0] = RGB((r * avg_mul) >> 20, (g * avg_mul) >> 20, (b * avg_mul) >> 20);
            uint32_t pa = row[CLAMP(xx - rad, 0, c->w - 1)], pb = row[CLAMP(xx + rad + 1, 0, c->w - 1)];
            r += C_R(pb) - C_R(pa); g += C_G(pb) - C_G(pa); b += C_B(pb) - C_B(pa);
        }
    }
    /* vertical pass from tmp back into the canvas */
    for (int xx = 0; xx < w; xx++) {
        uint32_t r = 0, g = 0, b = 0;
        for (int k = y0 - rad; k <= y0 + rad; k++) { int kk = CLAMP(k, ey0, ey1 - 1) - ey0; uint32_t p = tmp[kk * w + xx]; r += C_R(p); g += C_G(p); b += C_B(p); }
        for (int yy = y0; yy < y1; yy++) {
            if (!c->clip_rgn || c->clip_rgn_n <= 0 || canvas_in_clip(c, x0 + xx, yy))
                c->px[yy * c->stride + x0 + xx] = RGB((r * avg_mul) >> 20, (g * avg_mul) >> 20, (b * avg_mul) >> 20);
            uint32_t pa = tmp[(CLAMP(yy - rad, ey0, ey1 - 1) - ey0) * w + xx], pb = tmp[(CLAMP(yy + rad + 1, ey0, ey1 - 1) - ey0) * w + xx];
            r += C_R(pb) - C_R(pa); g += C_G(pb) - C_G(pa); b += C_B(pb) - C_B(pa);
        }
    }
}
