/* Logon visual rendering: backgrounds, sign-in/classic widgets, and previews.
 * The .WRLDLOGON file format and skin catalog live in src/wrldlogon/wrldlogon.c;
 * the interactive sign-in loop is in src/gui/logon.c; desktop styles are in
 * src/wrldstyle/ and src/gui/theme.c. */
#include "kernel.h"
#include "gfx.h"
#include "theme.h"
#include "wm.h"
#include "apps.h"
#include "disk.h"
#include "audio.h"
#include "fs.h"
#include "usb.h"
#include "logon.h"

/* ---------------- backgrounds ---------------- */
/* Backgrounds are cached: the screen redraws on every key and pointer move. */
typedef struct { canvas_t *c; uint32_t key; } bgcache_t;
static bgcache_t bgc[3];
static int bgc_next;

static uint32_t skin_key(const logon_skin_t *s, int w, int h) {
    uint32_t k = 2166136261u;
#define MIX(v) do { k ^= (uint32_t)(v); k *= 16777619u; } while (0)
    MIX(s->layout); MIX(w); MIX(h);
    for (int i = 0; i < LC_COUNT; i++) MIX(s->col[i]);
    for (const char *p = s->image; *p; p++) MIX(*p);
#undef MIX
    return k;
}

typedef struct { int cx, cy, rx, ry; uint32_t col; int a; } blob_t;
static uint32_t signin_sample(const logon_skin_t *s, int W, int H, int x, int y, const blob_t *b, int nb) {
    int t = CLAMP((y * 3 * 255 / MAX(H, 1) + x * 255 / MAX(W, 1)) / 4, 0, 255);
    uint32_t c = mix(s->col[LC_BG_TOP], s->col[LC_BG_BOTTOM], t);
    for (int i = 0; i < nb; i++) {
        int64_t dx = x - b[i].cx, dy = y - b[i].cy;
        int64_t d = dx * dx * 65536 / ((int64_t)b[i].rx * b[i].rx) + dy * dy * 65536 / ((int64_t)b[i].ry * b[i].ry);
        if (d >= 65536) continue;
        int64_t f = 65536 - d;
        f = f * f >> 16;                                 /* soft edge */
        c = mix(c, b[i].col, (int)(f * b[i].a >> 16));
    }
    return c;
}
static void signin_bg(canvas_t *c, const logon_skin_t *s) {
    int W = c->w, H = c->h;
    blob_t b[6] = {
        { W * 10 / 100, H * 18 / 100, W * 44 / 100, H * 56 / 100, s->col[LC_GLOW1], 175 },
        { W * 12 / 100, H * 78 / 100, W * 26 / 100, H * 30 / 100, darken(s->col[LC_BG_TOP], 30), 120 },
        { W * 46 / 100, H * 106 / 100, W * 42 / 100, H * 40 / 100, s->col[LC_GLOW1], 150 },
        { W * 62 / 100, H * 40 / 100, W * 26 / 100, H * 30 / 100, s->col[LC_GLOW2], 175 },
        { W * 102 / 100, H * 62 / 100, W * 24 / 100, H * 44 / 100, s->col[LC_GLOW3], 200 },
        { W * 84 / 100, H * 4 / 100, W * 30 / 100, H * 22 / 100, s->col[LC_GLOW2], 70 },
    };
    /* the glows are smooth, so sample every 8th pixel and interpolate */
    const int G = 8;
    int gw = W / G + 2, gh = H / G + 2;
    uint32_t *g = kmalloc((size_t)gw * gh * 4);
    if (!g) { gradient_v(c, 0, 0, W, H, s->col[LC_BG_TOP], s->col[LC_BG_BOTTOM]); return; }
    for (int j = 0; j < gh; j++) for (int i = 0; i < gw; i++) g[j * gw + i] = signin_sample(s, W, H, i * G, j * G, b, 6);
    for (int y = 0; y < H; y++) {
        int j = y / G, fy = (y % G) * 256 / G;
        uint32_t *row = c->px + y * c->stride;
        for (int x = 0; x < W; x++) {
            int i = x / G, fx = (x % G) * 256 / G;
            uint32_t a = g[j * gw + i], bb = g[j * gw + i + 1], cc = g[(j + 1) * gw + i], d = g[(j + 1) * gw + i + 1];
            int r = ((C_R(a) * (256 - fx) + C_R(bb) * fx) * (256 - fy) + (C_R(cc) * (256 - fx) + C_R(d) * fx) * fy) >> 16;
            int gg = ((C_G(a) * (256 - fx) + C_G(bb) * fx) * (256 - fy) + (C_G(cc) * (256 - fx) + C_G(d) * fx) * fy) >> 16;
            int bl = ((C_B(a) * (256 - fx) + C_B(bb) * fx) * (256 - fy) + (C_B(cc) * (256 - fx) + C_B(d) * fx) * fy) >> 16;
            /* a little ordered dither keeps the wide gradients from banding */
            int dth = ((x ^ y) & 1) - ((x >> 1 ^ y) & 1);
            row[x] = RGB(CLAMP(r + dth, 0, 255), CLAMP(gg + dth, 0, 255), CLAMP(bl + dth, 0, 255));
        }
    }
    kfree(g);
}
/* ---------------- Aurora / Blue / Galaxy backgrounds ---------------- */
static int tri_wave(int a, int period) {
    if (period <= 0) return 0;
    int m = a % (period * 2);
    if (m < 0) m += period * 2;
    int t = m < period ? m : 2 * period - m;
    return t * 256 / period;
}
static int smooth_band(int p, int center, int half) {
    if (half <= 0) return 0;
    int d = p - center; if (d < 0) d = -d;
    if (d >= half) return 0;
    int f = 256 - d * 256 / half;
    return (f * f) >> 8;
}
static uint32_t apply_blob(uint32_t c, int x, int y, int cx, int cy, int rx, int ry, uint32_t col, int a) {
    if (rx <= 0 || ry <= 0 || a <= 0) return c;
    int64_t dx = x - cx, dy = y - cy;
    int64_t d = dx * dx * 65536 / ((int64_t)rx * rx) + dy * dy * 65536 / ((int64_t)ry * ry);
    if (d >= 65536) return c;
    int64_t f = 65536 - d;
    f = f * f >> 16;
    int al = (int)(f * a >> 16);
    return mix(c, col, CLAMP(al, 0, 255));
}
typedef uint32_t (*bg_sample_t)(const logon_skin_t *s, int W, int H, int x, int y);
static void bg_render_grid(canvas_t *c, const logon_skin_t *s, bg_sample_t fn, int G) {
    int W = c->w, H = c->h;
    int gw = W / G + 2, gh = H / G + 2;
    uint32_t *g = kmalloc((size_t)gw * gh * 4);
    if (!g) { gradient_v(c, 0, 0, W, H, s->col[LC_BG_TOP], s->col[LC_BG_BOTTOM]); return; }
    for (int j = 0; j < gh; j++) for (int i = 0; i < gw; i++) g[j * gw + i] = fn(s, W, H, i * G, j * G);
    for (int y = 0; y < H; y++) {
        int j = y / G, fy = (y % G) * 256 / G;
        uint32_t *row = c->px + y * c->stride;
        for (int x = 0; x < W; x++) {
            int i = x / G, fx = (x % G) * 256 / G;
            uint32_t a = g[j * gw + i], bb = g[j * gw + i + 1], cc = g[(j + 1) * gw + i], d = g[(j + 1) * gw + i + 1];
            int r = ((C_R(a) * (256 - fx) + C_R(bb) * fx) * (256 - fy) + (C_R(cc) * (256 - fx) + C_R(d) * fx) * fy) >> 16;
            int gg = ((C_G(a) * (256 - fx) + C_G(bb) * fx) * (256 - fy) + (C_G(cc) * (256 - fx) + C_G(d) * fx) * fy) >> 16;
            int bl = ((C_B(a) * (256 - fx) + C_B(bb) * fx) * (256 - fy) + (C_B(cc) * (256 - fx) + C_B(d) * fx) * fy) >> 16;
            int dth = ((x ^ y) & 1) - (((x >> 1) ^ y) & 1);
            row[x] = RGB(CLAMP(r + dth, 0, 255), CLAMP(gg + dth, 0, 255), CLAMP(bl + dth, 0, 255));
        }
    }
    kfree(g);
}
static uint32_t aurora_sample(const logon_skin_t *s, int W, int H, int x, int y) {
    const uint32_t *k = s->col;
    int u = x * 256 / MAX(W, 1), v = y * 256 / MAX(H, 1);
    int t = CLAMP((v * 3 + u) / 4, 0, 255);
    uint32_t c = mix(k[LC_BG_TOP], k[LC_BG_BOTTOM], t);
    /* broad mint/white glow on the upper left */
    c = apply_blob(c, x, y, W * 6 / 100, H * 4 / 100, W * 60 / 100, H * 72 / 100, mix(k[LC_GLOW1], WHITE, 120), 190);
    c = apply_blob(c, x, y, W * 16 / 100, H * 18 / 100, W * 30 / 100, H * 34 / 100, WHITE, 110);
    /* aqua and deep blue glows */
    c = apply_blob(c, x, y, W * 84 / 100, H * 38 / 100, W * 46 / 100, H * 52 / 100, k[LC_GLOW2], 150);
    c = apply_blob(c, x, y, W * 96 / 100, H * 92 / 100, W * 52 / 100, H * 50 / 100, k[LC_GLOW3], 190);
    c = apply_blob(c, x, y, W * 46 / 100, H * 100 / 100, W * 60 / 100, H * 36 / 100, k[LC_BG_BOTTOM], 120);
    /* translucent curtains sweeping from upper left to lower right */
    int p = v - u * 60 / 100 + 16;
    int w1 = tri_wave(u * 3 + 20, 256) - 128;
    int w2 = tri_wave(u * 2 + 140, 256) - 128;
    int w3 = tri_wave(u * 4 + 70, 256) - 128;
    int b;
    b = smooth_band(p + w1 * 36 / 256, 42, 34);
    if (b) c = mix(c, mix(k[LC_GLOW1], WHITE, 160), b * 140 >> 8);
    b = smooth_band(p + w2 * 44 / 256, 96, 28);
    if (b) c = mix(c, mix(k[LC_GLOW2], WHITE, 90), b * 125 >> 8);
    b = smooth_band(p + w3 * 30 / 256, 158, 40);
    if (b) c = mix(c, mix(k[LC_GLOW3], WHITE, 90), b * 115 >> 8);
    b = smooth_band(p + w1 * 30 / 256, 66, 8);
    if (b) c = mix(c, WHITE, b * 95 >> 8);
    b = smooth_band(p + w2 * 42 / 256, 124, 8);
    if (b) c = mix(c, mix(k[LC_GLOW1], WHITE, 180), b * 85 >> 8);
    return c;
}
static void aurora_bg(canvas_t *c, const logon_skin_t *s) { bg_render_grid(c, s, aurora_sample, 8); }
static uint32_t blue_sample(const logon_skin_t *s, int W, int H, int x, int y) {
    const uint32_t *k = s->col;
    int u = x * 256 / MAX(W, 1), v = y * 256 / MAX(H, 1);
    int t = CLAMP((v * 4 + u) / 5, 0, 255);
    uint32_t c = mix(k[LC_BG_TOP], k[LC_BG_BOTTOM], t);
    /* darker top corners / edges, brighter blue centre-bottom */
    c = apply_blob(c, x, y, 0, 0, W * 46 / 100, H * 52 / 100, k[LC_BG_TOP], 160);
    c = apply_blob(c, x, y, W, H * 6 / 100, W * 36 / 100, H * 46 / 100, darken(k[LC_BG_TOP], 20), 140);
    c = apply_blob(c, x, y, W, H, W * 42 / 100, H * 54 / 100, darken(k[LC_BG_TOP], 10), 140);
    c = apply_blob(c, x, y, W * 48 / 100, H * 78 / 100, W * 64 / 100, H * 74 / 100, mix(k[LC_GLOW2], k[LC_BG_BOTTOM], 110), 150);
    c = apply_blob(c, x, y, W * 42 / 100, H * 74 / 100, W * 34 / 100, H * 40 / 100, k[LC_GLOW3], 120);
    c = apply_blob(c, x, y, W * 36 / 100, H * 72 / 100, W * 22 / 100, H * 26 / 100, mix(k[LC_GLOW3], WHITE, 130), 95);
    c = apply_blob(c, x, y, W * 28 / 100, H * 82 / 100, W * 34 / 100, H * 30 / 100, mix(k[LC_GLOW2], WHITE, 110), 120);
    /* broad glossy diagonal streaks from upper left toward lower right */
    int p = v - u * 68 / 100 + 12;
    int w1 = tri_wave(u * 2 + 40, 256) - 128;
    int w2 = tri_wave(u * 3 + 180, 256) - 128;
    int b;
    b = smooth_band(p + w1 * 30 / 256, 58, 52);
    if (b) c = mix(c, mix(k[LC_GLOW2], WHITE, 90), b * 105 >> 8);
    b = smooth_band(p + w2 * 38 / 256, 118, 46);
    if (b) c = mix(c, mix(k[LC_GLOW3], WHITE, 110), b * 95 >> 8);
    b = smooth_band(p + w1 * 26 / 256, 184, 54);
    if (b) c = mix(c, mix(k[LC_GLOW3], WHITE, 130), b * 100 >> 8);
    b = smooth_band(p + w2 * 30 / 256, 84, 10);
    if (b) c = mix(c, WHITE, b * 125 >> 8);
    b = smooth_band(p + w1 * 20 / 256, 148, 8);
    if (b) c = mix(c, mix(k[LC_GLOW3], WHITE, 180), b * 110 >> 8);
    b = smooth_band(p + w2 * 34 / 256, 214, 12);
    if (b) c = mix(c, WHITE, b * 95 >> 8);
    return c;
}
static void blue_bg(canvas_t *c, const logon_skin_t *s) { bg_render_grid(c, s, blue_sample, 8); }
static uint32_t galaxy_sample(const logon_skin_t *s, int W, int H, int x, int y) {
    const uint32_t *k = s->col;
    int u = x * 256 / MAX(W, 1), v = y * 256 / MAX(H, 1);
    int t = CLAMP((v * 3 + u) / 4, 0, 255);
    uint32_t c = mix(k[LC_BG_TOP], k[LC_BG_BOTTOM], t);
    c = apply_blob(c, x, y, W * 70 / 100, H * 46 / 100, W * 50 / 100, H * 60 / 100, k[LC_GLOW1], 130);
    c = apply_blob(c, x, y, W * 82 / 100, H * 58 / 100, W * 36 / 100, H * 44 / 100, k[LC_GLOW2], 110);
    c = apply_blob(c, x, y, W * 32 / 100, H * 70 / 100, W * 44 / 100, H * 52 / 100, k[LC_GLOW3], 120);
    c = apply_blob(c, x, y, W * 10 / 100, H * 10 / 100, W * 36 / 100, H * 40 / 100, lighten(k[LC_BG_TOP], 40), 100);
    int p = v - u * 78 / 100 + 90;
    int w1 = tri_wave(u * 2 + 30, 256) - 128;
    int w2 = tri_wave(u * 3 + 160, 256) - 128;
    int b;
    b = smooth_band(p + w1 * 40 / 256, 70, 46);
    if (b) c = mix(c, mix(k[LC_GLOW2], WHITE, 70), b * 135 >> 8);
    b = smooth_band(p + w2 * 34 / 256, 124, 38);
    if (b) c = mix(c, k[LC_GLOW1], b * 130 >> 8);
    b = smooth_band(p + w1 * 30 / 256, 178, 42);
    if (b) c = mix(c, mix(k[LC_GLOW2], k[LC_GLOW1], 100), b * 110 >> 8);
    b = smooth_band(p + w2 * 28 / 256, 92, 9);
    if (b) c = mix(c, mix(k[LC_GLOW2], WHITE, 150), b * 120 >> 8);
    b = smooth_band(p + w1 * 22 / 256, 150, 8);
    if (b) c = mix(c, mix(k[LC_GLOW1], WHITE, 120), b * 100 >> 8);
    b = smooth_band(p - w2 * 24 / 256, 210, 30);
    if (b) c = mix(c, mix(k[LC_GLOW3], k[LC_GLOW1], 90), b * 90 >> 8);
    return c;
}
static uint32_t xs32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *state = x;
    return x;
}
static void galaxy_bg(canvas_t *c, const logon_skin_t *s) {
    int W = c->w, H = c->h;
    bg_render_grid(c, s, galaxy_sample, 8);
    uint32_t seed = 0x9E3779B9u ^ ((uint32_t)W * 73856093u) ^ ((uint32_t)H * 19349663u);
    if (!seed) seed = 1;
    int count = CLAMP(W * H / 2600, 200, 380);
    for (int i = 0; i < count; i++) {
        uint32_t r1 = xs32(&seed), r2 = xs32(&seed);
        int x = (int)((r1 >> 8) % (uint32_t)MAX(W, 1));
        int y = (int)((r2 >> 8) % (uint32_t)MAX(H, 1));
        int bright = 90 + (int)((r1 & 0xFF) * 150 / 255);
        uint32_t col = (i % 7 == 0) ? mix(HEX(0x9CC8FF), WHITE, 90) : (i % 5 == 0 ? HEX(0xCFE0FF) : WHITE);
        if ((r2 & 0xFF) > 244) {
            blend_pixel(c, x, y, col, MIN(255, bright + 20));
            blend_pixel(c, x - 1, y, col, bright / 2);
            blend_pixel(c, x + 1, y, col, bright / 2);
            blend_pixel(c, x, y - 1, col, bright / 2);
            blend_pixel(c, x, y + 1, col, bright / 2);
        } else blend_pixel(c, x, y, col, bright);
    }
    /* a few brighter glints with small cross flares */
    for (int i = 0; i < 6; i++) {
        uint32_t r1 = xs32(&seed), r2 = xs32(&seed);
        int x = 8 + (int)((r1 >> 8) % (uint32_t)MAX(W - 16, 1));
        int y = 8 + (int)((r2 >> 8) % (uint32_t)MAX(H - 16, 1));
        blend_pixel(c, x, y, WHITE, 240);
        for (int k = 1; k <= 2; k++) {
            int a = 150 / (k + 1);
            blend_pixel(c, x - k, y, WHITE, a); blend_pixel(c, x + k, y, WHITE, a);
            blend_pixel(c, x, y - k, WHITE, a); blend_pixel(c, x, y + k, WHITE, a);
        }
    }
}
#define CLASSIC_BAR 76
static void classic_bg(canvas_t *c, const logon_skin_t *s) {
    int W = c->w, H = c->h, top = CLASSIC_BAR, bot = CLASSIC_BAR;
    const uint32_t *k = s->col;
    gradient_v(c, 0, 0, W, top, k[LC_BG_TOP], k[LC_BG_BOTTOM]);
    gradient_h(c, 0, top - 2, W / 2, 2, k[LC_GLOW2], k[LC_GLOW3]);
    gradient_h(c, W / 2, top - 2, W - W / 2, 2, k[LC_GLOW3], k[LC_GLOW2]);
    for (int y = top; y < H - bot; y++)
        for (int x = 0; x < W; x++) {
            int dx = x - W / 4, dy = y - H / 3;
            int d = (dx * dx + dy * dy) / 900;
            c->px[y * c->stride + x] = mix(k[LC_GLOW1], k[LC_GLOW2], MIN(255, d));
        }
    gradient_v(c, 0, H - bot, W, bot, k[LC_BG_BOTTOM], k[LC_BG_TOP]);
    gradient_h(c, 0, H - bot, W / 2, 2, k[LC_ACCENT], lighten(k[LC_ACCENT], 90));
    gradient_h(c, W / 2, H - bot, W - W / 2, 2, lighten(k[LC_ACCENT], 90), k[LC_ACCENT]);
}
/* a picture, scaled to cover the whole canvas */
static bool image_bg(canvas_t *c, const char *path) {
    uint32_t n; uint8_t *d = vfs_read_file(path, &n);
    if (!d) return false;
    char err[64];
    canvas_t *im = image_decode(d, n, err, sizeof err);
    kfree(d);
    if (!im) { klog("logon: %s: %s", path, err); return false; }
    int w = c->w, h = im->h * c->w / MAX(im->w, 1);
    if (h < c->h) { h = c->h; w = im->w * c->h / MAX(im->h, 1); }
    rect_t old = canvas_push_clip(c, R(0, 0, c->w, c->h));
    blit_scaled_alpha(c, R((c->w - w) / 2, (c->h - h) / 2, w, h), im, 255);
    c->clip = old;
    canvas_free(im);
    return true;
}
void logon_background(canvas_t *c, const logon_skin_t *s) {
    uint32_t key = skin_key(s, c->w, c->h);
    for (int i = 0; i < 3; i++)
        if (bgc[i].c && bgc[i].key == key && bgc[i].c->w == c->w && bgc[i].c->h == c->h) {
            for (int y = 0; y < c->h; y++) memcpy(c->px + y * c->stride, bgc[i].c->px + y * bgc[i].c->stride, (size_t)c->w * 4);
            return;
        }
    canvas_t *n = canvas_new(c->w, c->h);
    canvas_t *dst = n ? n : c;
    bool drawn = s->image[0] && image_bg(dst, s->image);
    if (!drawn) {
        if (s->layout == LOGON_LAYOUT_CLASSIC) classic_bg(dst, s);
        else if (s->layout == LOGON_LAYOUT_AURORA) aurora_bg(dst, s);
        else if (s->layout == LOGON_LAYOUT_BLUE) blue_bg(dst, s);
        else if (s->layout == LOGON_LAYOUT_GALAXY) galaxy_bg(dst, s);
        else signin_bg(dst, s);
    }
    if (!n) return;
    bgcache_t *e = &bgc[bgc_next]; bgc_next = (bgc_next + 1) % 3;
    if (e->c) canvas_free(e->c);
    e->c = n; e->key = key;
    for (int y = 0; y < c->h; y++) memcpy(c->px + y * c->stride, n->px + y * n->stride, (size_t)c->w * 4);
}

/* ---------------- shared pieces ---------------- */
#define DIVIDER_PNG "C:\\WRLD\\Resources\\Logon Divider.png"
static canvas_t *divider_img;
static bool divider_tried;
static void draw_divider(canvas_t *c, int x, int y0, int h) {
    if (!divider_tried) {
        divider_tried = true;
        uint32_t n; uint8_t *d = vfs_read_file(DIVIDER_PNG, &n);
        if (d) {
            char err[64];
            divider_img = image_decode(d, n, err, sizeof err);
            if (!divider_img) klog("logon: %s: %s", DIVIDER_PNG, err);
            kfree(d);
        }
    }
    if (!divider_img || divider_img->h <= 0 || h <= 0) {
        for (int y = 0; y < h; y++) {
            int dd = ABSDIFF(2 * y, h) * 255 / MAX(h, 1);
            blend_pixel(c, x, y0 + y, WHITE, 216 - 216 * MIN(255, dd) / 255);
        }
        return;
    }
    canvas_t *im = divider_img;
    for (int y = 0; y < h; y++) {
        int sy = (int)((int64_t)y * im->h / h);
        for (int i = 0; i < im->w; i++) {
            uint32_t p = im->px[sy * im->stride + i];
            int a = p >> 24;
            if (a) blend_pixel(c, x - im->w / 2 + i, y0 + y, p | 0xFF000000u, a);
        }
    }
}
static void underline(canvas_t *c, int font, int x, int y, const char *s, int n, uint32_t col) {
    hline(c, x, y + font_ascent(font) + 2, text_width_n(font, s, n), col);
}
/* a rounded "pill" button with the first letter underlined, as access keys were shown */
static void pill(canvas_t *c, rect_t r, const char *label, const logon_skin_t *s, bool hot) {
    uint32_t top = s->col[LC_BUTTON_TOP], bot = s->col[LC_BUTTON_BOTTOM], tx = s->col[LC_BUTTON_TEXT];
    if (hot) { top = lighten(top, 30); bot = mix(bot, s->col[LC_GLOW1], 60); }
    int rad = r.h / 2;
    fill_round_rect_blend(c, r.x + 1, r.y + 2, r.w, r.h, rad, BLACK, 50);
    fill_round_rect(c, r.x, r.y, r.w, r.h, rad, mix(tx, bot, 110));
    gradient_round_rect(c, r.x + 1, r.y + 1, r.w - 2, r.h - 2, rad - 1, top, bot);
    fill_round_rect_blend(c, r.x + 3, r.y + 2, r.w - 6, (r.h - 4) / 2, rad - 2, WHITE, 70);
    int tw = text_width(FONT_UI_BOLD, label);
    int x = r.x + (r.w - tw) / 2, y = r.y + (r.h - font_height(FONT_UI_BOLD)) / 2;
    draw_text(c, FONT_UI_BOLD, x, y, label, tx);
    underline(c, FONT_UI_BOLD, x, y, label, 1, tx);
}
/* the account picture in a white frame with a soft shadow */
static void framed_picture(canvas_t *c, int x, int y, int size, uint32_t frame, int alpha) {
    fill_round_rect_blend(c, x + 3, y + 4, size + 4, size + 4, 5, BLACK, 70 * alpha / 255);
    fill_round_rect_blend(c, x, y, size + 4, size + 4, 5, frame, alpha);
    if (alpha >= 250) draw_user_picture(c, user_picture, size, x + 2, y + 2);
    else {
        /* dimmed: draw it into a scratch canvas and blend */
        canvas_t *t = canvas_new(size, size);
        if (!t) return;
        for (int i = 0; i < size * size; i++) t->px[i] = 0;
        draw_user_picture(t, user_picture, size, 0, 0);
        for (int i = 0; i < size * size; i++) if (t->px[i]) t->px[i] = (t->px[i] & 0xFFFFFF) | ((uint32_t)alpha << 24);
        blit_alpha(c, x + 2, y + 2, t, 255);
        canvas_free(t);
    }
}
static const char *const month_names[12] = { "January", "February", "March", "April", "May", "June", "July",
                                              "August", "September", "October", "November", "December" };
static void format_clock(bool preview, char *tm, int tcap, char *dt, int dcap) {
    rtc_time_t t;
    if (preview) { memset(&t, 0, sizeof t); t.hour = 10; t.minute = 32; t.year = 2003; t.month = 3; t.day = 25; }
    else rtc_now(&t);
    if (clock_24h) snprintf(tm, tcap, "%02d:%02d", t.hour, t.minute);
    else snprintf(tm, tcap, "%d:%02d %s", t.hour % 12 ? t.hour % 12 : 12, t.minute, t.hour < 12 ? "AM" : "PM");
    snprintf(dt, dcap, "%s %d, %d", month_names[CLAMP(t.month, 1, 12) - 1], t.day, t.year);
}

/* ---------------- the sign-in layout ---------------- */
static void glass_panel(canvas_t *c, rect_t r, int fade, const logon_skin_t *s) {
    uint32_t top = s->col[LC_PANEL_TOP], bot = s->col[LC_PANEL_BOTTOM];
    int rad = 8;
    for (int j = 0; j < r.h; j++) {
        uint32_t col = mix(top, bot, j * 255 / MAX(1, r.h - 1));
        for (int i = 0; i < r.w; i++) {
            int a = 235;
            if (i > r.w - fade) a = a * (r.w - i) / MAX(1, fade);
            /* round the left corners */
            if (i < rad && (j < rad || j >= r.h - rad)) {
                int dx = rad - i, dy = j < rad ? rad - j : j - (r.h - rad - 1);
                if (dx * dx + dy * dy > rad * rad) continue;
            }
            blend_pixel(c, r.x + i, r.y + j, col, a);
        }
    }
    /* thin white edge, fading out with the panel */
    for (int i = rad; i < r.w; i++) {
        int a = 200; if (i > r.w - fade) a = a * (r.w - i) / MAX(1, fade);
        blend_pixel(c, r.x + i, r.y, WHITE, a);
        blend_pixel(c, r.x + i, r.y + r.h - 1, WHITE, a * 3 / 4);
    }
    for (int j = rad; j < r.h - rad; j++) blend_pixel(c, r.x, r.y + j, WHITE, 200);
    for (int k = 0; k < rad; k++) {     /* corner arcs */
        int dy = rad; while (dy > 0 && (rad - k) * (rad - k) + (rad - dy + 1) * (rad - dy + 1) <= rad * rad) dy--;
        blend_pixel(c, r.x + k, r.y + dy, WHITE, 200);
        blend_pixel(c, r.x + k, r.y + r.h - 1 - dy, WHITE, 160);
    }
    /* a glossy band across the top half */
    for (int j = 1; j < r.h / 2; j++) for (int i = 1; i < r.w - fade; i++) {
        if (i < rad && j < rad) { int dx = rad - i, dy = rad - j; if (dx * dx + dy * dy > rad * rad) continue; }
        blend_pixel(c, r.x + i, r.y + j, WHITE, 40 - 40 * j / (r.h / 2));
    }
}
static void power_glyph(canvas_t *c, int cx, int cy, uint32_t col, uint32_t bg) {
    draw_circle(c, cx, cy, 5, col);
    fill_rect(c, cx - 2, cy - 6, 5, 4, bg);              /* gap at the top for the stroke */
    vline(c, cx, cy - 7, 6, col);
}
/* the Help and Settings panel, both layouts */
static void help_panel(canvas_t *c, const logon_skin_t *s, logon_state_t *st, int px, int py) {
    const uint32_t *k = s->col;
    {
        rect_t r = R(px, py, 304, 176);
        fill_round_rect_blend(c, r.x + 3, r.y + 4, r.w, r.h, 8, BLACK, 70);
        fill_round_rect(c, r.x, r.y, r.w, r.h, 8, WHITE);
        gradient_round_rect(c, r.x + 1, r.y + 1, r.w - 2, r.h - 2, 7, k[LC_PANEL_TOP], k[LC_PANEL_BOTTOM]);
        uint32_t pt = k[LC_PANEL_TEXT];
        draw_text(c, FONT_UI_BOLD, r.x + 14, r.y + 12, "Help and Settings", pt);
        int y = r.y + 32;
        y += draw_text_wrapped(c, FONT_UI, r.x + 14, y, r.w - 28,
            "Click your name, type your password and press Enter. To make your own look for this screen, "
            "use Logon Skin Maker after you sign in.", pt, 2) + 10;
        int cur = logon_skin_current_index(), cnt = logon_skin_count();
        char b[96]; snprintf(b, sizeof b, "Logon skin: %s (%d of %d)", logon_skin_get(cur)->name, cur + 1, cnt);
        draw_text_ellipsis(c, FONT_UI_BOLD, r.x + 14, y, r.w - 28, b, pt);
        st->hit[HIT_NEXT_SKIN] = R(r.x + 14, r.y + r.h - 40, 110, 28);
        pill(c, st->hit[HIT_NEXT_SKIN], "Next skin", s, st->hot == HIT_NEXT_SKIN);
        st->hit[HIT_HELP_CLOSE] = R(r.x + r.w - 90, r.y + r.h - 40, 76, 28);
        pill(c, st->hit[HIT_HELP_CLOSE], "Close", s, st->hot == HIT_HELP_CLOSE);
    }
}
static void signin_render(canvas_t *c, const logon_skin_t *s, logon_state_t *st) {
    int W = c->w, H = c->h;
    const uint32_t *k = s->col;
    logon_background(c, s);

    /* top right: the Power Off / Help and Settings tab */
    const char *pl = "Power Off", *hl = "Help and Settings";
    int hw = s->show_help ? text_width(FONT_UI_BOLD, hl) : 0, pw = text_width(FONT_UI_BOLD, pl);
    int hx = W - 14 - hw;                                /* help label */
    int px = s->show_help ? hx - 22 - 30 - pw : W - 14 - pw;
    int tab_x = px - 22 - 26;
    for (int y = 0; y < 30; y++) {
        int lx = tab_x + (30 - y) * (30 - y) / 30;       /* curved, slanting left edge */
        uint32_t col = mix(mix(k[LC_GLOW3], WHITE, 70), mix(k[LC_BG_BOTTOM], k[LC_GLOW3], 140), y * 255 / 29);
        for (int x = lx; x < W; x++) blend_pixel(c, x, y, col, x < lx + 2 ? 120 : 215);
    }
    for (int x = tab_x; x < W; x++) { blend_pixel(c, x, 30, WHITE, 140); blend_pixel(c, x, 31, BLACK, 50); }
    st->hit[HIT_POWER] = R(px - 22, 2, pw + 26, 26);
    fill_circle(c, px - 12, 14, 8, mix(k[LC_ACCENT], WHITE, st->hot == HIT_POWER ? 60 : 0));
    draw_circle(c, px - 12, 14, 8, darken(k[LC_ACCENT], 60));
    power_glyph(c, px - 12, 15, WHITE, mix(k[LC_ACCENT], WHITE, st->hot == HIT_POWER ? 60 : 0));
    uint32_t lc = st->hot == HIT_POWER ? mix(k[LC_TEXT], HEX(0xFFE08A), 160) : k[LC_TEXT];
    draw_text(c, FONT_UI_BOLD, px, 8, pl, lc); underline(c, FONT_UI_BOLD, px, 8, pl, -1, lc);
    if (s->show_help) {
        st->hit[HIT_HELP] = R(hx - 22, 2, hw + 26, 26);
        fill_circle(c, hx - 12, 14, 8, st->hot == HIT_HELP || st->help ? HEX(0xFFE8A0) : WHITE);
        draw_circle(c, hx - 12, 14, 8, mix(k[LC_BG_TOP], WHITE, 90));
        draw_text(c, FONT_UI_BOLD, hx - 15, 8, "?", k[LC_BG_TOP]);
        lc = st->hot == HIT_HELP ? mix(k[LC_TEXT], HEX(0xFFE08A), 160) : k[LC_TEXT];
        draw_text(c, FONT_UI_BOLD, hx, 8, hl, lc); underline(c, FONT_UI_BOLD, hx, 8, hl, -1, lc);
    }

    /* the clock */
    if (s->show_clock) {
        char tm[24], dt[40]; format_clock(st->preview, tm, sizeof tm, dt, sizeof dt);
        int tw = text_width(FONT_HUGE, tm), x = W - 18 - tw;
        draw_text(c, FONT_HUGE, x + 1, 43, tm, mix(k[LC_BG_TOP], BLACK, 120));
        draw_text(c, FONT_HUGE, x, 42, tm, k[LC_TEXT]);
        draw_text(c, FONT_UI, x, 76, dt, k[LC_TEXT]);
    }

    /* top left: title, logo, subtitle */
    if (s->title[0]) {
        draw_text(c, FONT_DISPLAY_BI, 17, 7, s->title, mix(k[LC_BG_TOP], BLACK, 100));
        draw_text(c, FONT_DISPLAY_BI, 16, 6, s->title, k[LC_SUBTEXT]);
    }
    int lx = 66;
    if (s->show_globe) { draw_globe(c, lx, 42, 64, -36 + st->frame * 2); lx += 70; }
    draw_wordmark(c, lx, 50, WORDMARK_MEDIUM, k[LC_TEXT]);
    if (s->subtitle[0]) draw_text(c, FONT_WEB_I, lx + 2, 98, s->subtitle, k[LC_TEXT]);

    /* the account */
    int ty = MAX(146, H * 19 / 100);
    if (!st->selected) {
        bool hot = st->hot == HIT_USER;
        st->hit[HIT_USER] = R(80, ty - 6, 280, 64);
        framed_picture(c, 88, ty, 48, hot ? WHITE : mix(k[LC_BG_BOTTOM], WHITE, 170), hot ? 255 : 200);
        uint32_t nc = hot ? k[LC_TEXT] : mix(k[LC_BG_BOTTOM], k[LC_TEXT], 170);
        draw_text(c, FONT_UI_BOLD, 148, ty + 6, user_name, nc);
        draw_text(c, FONT_UI, 148, ty + 21, user_password[0] ? "Password protected" : "Click to sign in",
                  hot ? k[LC_SUBTEXT] : mix(k[LC_BG_BOTTOM], k[LC_SUBTEXT], 150));
    } else {
        rect_t pr = R(78, ty - 8, 320, 70);
        glass_panel(c, pr, 70, s);
        st->hit[HIT_USER] = R(pr.x, pr.y, 62, pr.h);
        framed_picture(c, 88, ty, 48, WHITE, 255);
        uint32_t pt = k[LC_PANEL_TEXT];
        draw_text(c, FONT_UI_BOLD, 148, ty - 1, user_name, pt);
        char on[64]; snprintf(on, sizeof on, "on %s", computer_name);
        draw_text(c, FONT_UI, 148, ty + 12, on, mix(pt, k[LC_PANEL_BOTTOM], 60));
        if (st->logging_in) {
            draw_text(c, FONT_UI_BOLD, 148, ty + 32, "Signing in", pt);
            int dx = 148 + text_width(FONT_UI_BOLD, "Signing in") + 8;
            for (int i = 0; i < 3; i++) fill_circle(c, dx + i * 10, ty + 39, 3, ((st->frame / 6) % 3) == i ? pt : mix(pt, k[LC_PANEL_BOTTOM], 190));
        } else if (user_password[0] || st->preview) {
            rect_t b = R(148, ty + 30, 122, 20);
            st->hit[HIT_PW] = b;
            fill_rect(c, b.x, b.y, b.w, b.h, WHITE);
            draw_rect(c, b.x, b.y, b.w, b.h, HEX(0x7F9DB9));
            if (!st->pw_len) {
                draw_text(c, FONT_UI, b.x + 4, b.y + 4, "Enter your password", HEX(0x9A9A9A));
                vline(c, b.x + 3, b.y + 3, b.h - 6, BLACK);
            } else {
                int n = MIN(st->pw_len, 14);
                for (int i = 0; i < n; i++) fill_circle(c, b.x + 8 + i * 7, b.y + b.h / 2, 2, BLACK);
                vline(c, b.x + 6 + n * 7, b.y + 3, b.h - 6, BLACK);
            }
            st->hit[HIT_SIGNIN] = R(280, ty + 26, 80, 28);
            pill(c, st->hit[HIT_SIGNIN], "Sign In", s, st->hot == HIT_SIGNIN);
        } else {
            st->hit[HIT_SIGNIN] = R(148, ty + 28, 80, 28);
            pill(c, st->hit[HIT_SIGNIN], "Sign In", s, st->hot == HIT_SIGNIN);
        }
        if (st->bad_pw) draw_text(c, FONT_UI_BOLD, 148, pr.y + pr.h + 8, "Incorrect password. Please try again.", HEX(0xFFD070));
    }

    /* bottom: guest, brand, notices */
    if (s->show_guest) {
        const char *g = "Sign in as Guest";
        st->hit[HIT_GUEST] = R(22, H - 48, text_width(FONT_UI_BOLD, g) + 26, 28);
        pill(c, st->hit[HIT_GUEST], g, s, st->hot == HIT_GUEST);
    }
    if (st->notice) draw_text(c, FONT_UI_BOLD, 22, H - 76, st->notice, HEX(0xFFD070));
    if (s->brand[0]) {
        int bw = text_width(FONT_DISPLAY_BI, s->brand);
        draw_text(c, FONT_DISPLAY_BI, W - bw - 17, H - 45, s->brand, mix(k[LC_BG_TOP], BLACK, 100));
        draw_text(c, FONT_DISPLAY_BI, W - bw - 18, H - 46, s->brand, k[LC_TEXT]);
    }

    if (st->help && s->show_help) help_panel(c, s, st, W - 318, 38);
}

/* ---------------- the classic layout ---------------- */
/* the selected account: a band in the panel colours from the tile's rounded left end,
 * fading out to the right, with a light top edge (as XP draws the account being signed in) */
static void selected_band(canvas_t *c, rect_t t, const uint32_t *k) {
    int rad = 8, solid = t.w * 55 / 100;
    for (int i = 0; i < t.w; i++) {
        int a = i < solid ? 235 : 235 * (t.w - i) / MAX(1, t.w - solid);
        int inset = 0;
        if (i < rad) { int d = rad - i; while (inset < rad && (rad - inset) * (rad - inset) + d * d > rad * rad) inset++; }
        if (inset * 2 >= t.h) continue;
        for (int y = t.y + inset; y < t.y + t.h - inset; y++)
            blend_rect(c, t.x + i, y, 1, 1, mix(k[LC_PANEL_TOP], k[LC_PANEL_BOTTOM], (y - t.y) * 255 / MAX(1, t.h - 1)), a);
        blend_rect(c, t.x + i, t.y + inset, 1, 1, WHITE, a * 90 / 255);
    }
}
/* a small square button with a white edge: the green "sign in" arrow and the blue "?" */
static void square_button(canvas_t *c, rect_t r, uint32_t top, uint32_t bot, bool hot) {
    fill_round_rect_blend(c, r.x + 1, r.y + 2, r.w, r.h, 3, BLACK, 60);
    fill_round_rect(c, r.x, r.y, r.w, r.h, 3, WHITE);
    gradient_round_rect(c, r.x + 1, r.y + 1, r.w - 2, r.h - 2, 2, hot ? mix(top, WHITE, 60) : top, hot ? mix(bot, WHITE, 40) : bot);
    fill_round_rect_blend(c, r.x + 2, r.y + 2, r.w - 4, (r.h - 4) / 2, 2, WHITE, 50);
}
static void classic_render(canvas_t *c, const logon_skin_t *s, logon_state_t *st) {
    int W = c->w, H = c->h;
    const uint32_t *k = s->col;
    logon_background(c, s);
    draw_divider(c, W / 2, CLASSIC_BAR + 40, H - 2 * CLASSIC_BAR - 80);
    int lx = W / 2 - 330;
    if (s->show_globe) draw_globe(c, lx + 88, H / 2 - 150, 96, -36 + st->frame * 2);
    draw_wordmark(c, lx + 190, H / 2 - 126, WORDMARK_MEDIUM, k[LC_TEXT]);
    const char *msg = st->logging_in ? (s->title[0] ? s->title : "welcome") : s->subtitle;
    int f = st->logging_in ? FONT_XL : FONT_LARGE;
    draw_text(c, f, W / 2 - 30 - text_width(f, msg), H / 2 - 10, msg, k[LC_TEXT]);
    if (!st->logging_in && st->ask_pw) {
        /* typing the password: the account on its band, the box, the arrow and the ? */
        rect_t t = R(W / 2 + 30, H / 2 - 40, 360, 74);
        st->hit[HIT_USER] = R(t.x, t.y, 70, t.h);
        selected_band(c, t, k);
        fill_round_rect(c, t.x + 8, t.y + 10, 54, 54, 5, HEX(0xF0A830));          /* the selected account's gold frame */
        draw_user_picture(c, user_picture, 48, t.x + 11, t.y + 13);
        draw_text_ellipsis(c, FONT_LARGE, t.x + 74, t.y + 8, t.w - 90, user_name, k[LC_TEXT]);
        draw_text(c, FONT_SMALL, t.x + 74, t.y + 33, "Type your password", k[LC_TEXT]);
        rect_t pr = R(t.x + 70, t.y + 49, 162, 26);
        st->hit[HIT_PW] = pr;
        fill_round_rect(c, pr.x, pr.y, pr.w, pr.h, 4, HEX(0x7F9DB9));
        fill_round_rect(c, pr.x + 1, pr.y + 1, pr.w - 2, pr.h - 2, 3, WHITE);
        int n = MIN(st->pw_len, (pr.w - 20) / 9), dx = pr.x + 9;
        for (int i = 0; i < n; i++, dx += 9) fill_circle(c, dx, pr.y + pr.h / 2, 3, BLACK);       /* one dot a character */
        if ((st->frame / 25) % 2 == 0 || st->preview) fill_rect(c, dx - 3, pr.y + 5, 1, pr.h - 10, BLACK);   /* the caret */
        rect_t go = R(pr.x + pr.w + 10, pr.y + 1, 24, 24), hp = R(go.x + go.w + 8, go.y, 24, 24);
        st->hit[HIT_SIGNIN] = go; st->hit[HIT_HINT] = hp;
        square_button(c, go, HEX(0x58C050), HEX(0x2C8A26), st->hot == HIT_SIGNIN);
        int ax = go.x + 6, ay = go.y + 12;                                                       /* a white arrow */
        fill_rect(c, ax, ay - 2, 8, 5, WHITE);
        for (int i = 0; i < 7; i++) fill_rect(c, ax + 8 + i, ay - 6 + i, 1, 13 - 2 * i, WHITE);
        square_button(c, hp, HEX(0x5C8CF0), HEX(0x2050C8), st->hot == HIT_HINT);
        draw_text(c, FONT_UI_BOLD, hp.x + (hp.w - text_width(FONT_UI_BOLD, "?")) / 2, hp.y + (hp.h - font_height(FONT_UI_BOLD)) / 2, "?", WHITE);
        /* "?": the password hint the account's owner wrote down; a wrong password says so too */
        const char *hint = settings_get("password_hint");
        char hb[160];
        if (st->hint) snprintf(hb, sizeof hb, "Password hint: %s", hint && hint[0] ? hint : "(none was set for this account)");
        const char *note = st->hint ? hb : st->bad_pw ? "Did you forget your password? Please type it again (letters must be in the right case), or click ? for your hint." : NULL;
        if (note) {
            rect_t b = R(pr.x, pr.y + pr.h + 10, 300, 0);
            b.h = text_wrapped_height(FONT_UI, b.w - 20, note, 2) + 16;
            fill_round_rect_blend(c, b.x + 2, b.y + 3, b.w, b.h, 6, BLACK, 60);
            fill_round_rect(c, b.x, b.y, b.w, b.h, 6, HEX(0x808080));
            fill_round_rect(c, b.x + 1, b.y + 1, b.w - 2, b.h - 2, 5, HEX(0xFFFFE1));       /* a balloon tip, as XP shows */
            draw_text_wrapped(c, FONT_UI, b.x + 10, b.y + 8, b.w - 20, note, BLACK, 2);
        }
    } else if (!st->logging_in) {
        rect_t t = R(W / 2 + 30, H / 2 - 40, 300, 70);
        st->hit[HIT_USER] = t;
        bool hot = st->hot == HIT_USER;
        if (hot) gradient_h(c, t.x, t.y, t.w, t.h, k[LC_PANEL_TOP], k[LC_PANEL_BOTTOM]);
        fill_round_rect(c, t.x + 8, t.y + 8, 54, 54, 5, hot ? k[LC_BUTTON_TOP] : k[LC_BUTTON_BOTTOM]);
        draw_user_picture(c, user_picture, 48, t.x + 11, t.y + 11);
        draw_text(c, FONT_LARGE, t.x + 76, t.y + 24, user_name, k[LC_TEXT]);
    } else {
        for (int i = 0; i < 3; i++) {
            int a = ((st->frame / 6) % 3) == i ? 255 : 90;
            fill_circle(c, W / 2 + 40 + i * 16, H / 2, 4, mix(k[LC_GLOW2], k[LC_TEXT], a));
        }
    }
    /* Help and Settings, at the right of the top bar */
    if (s->show_help) {
        const char *hl = "Help and Settings";
        int hw = text_width(FONT_UI_BOLD, hl), hx = W - hw - 26, hy = (CLASSIC_BAR - font_height(FONT_UI_BOLD)) / 2;
        st->hit[HIT_HELP] = R(hx - 24, hy - 6, hw + 30, font_height(FONT_UI_BOLD) + 12);
        bool hh = st->hot == HIT_HELP || st->help;
        fill_circle(c, hx - 12, hy + font_height(FONT_UI_BOLD) / 2, 8, hh ? HEX(0xFFE8A0) : WHITE);
        draw_text(c, FONT_UI_BOLD, hx - 15, hy, "?", k[LC_BG_TOP]);
        uint32_t lc = st->hot == HIT_HELP ? mix(k[LC_TEXT], HEX(0xFFE08A), 160) : k[LC_TEXT];
        draw_text(c, FONT_UI_BOLD, hx, hy, hl, lc); underline(c, FONT_UI_BOLD, hx, hy, hl, -1, lc);
        if (st->help) help_panel(c, s, st, W - 318, CLASSIC_BAR + 8);
    }
    int bx = 30, by = H - 52;
    st->hit[HIT_POWER] = R(bx, by, 180, 32);
    draw_icon(c, ICON_POWER, 32, bx, by);
    draw_text(c, FONT_UI_BOLD, bx + 40, by + 9, "Turn off computer", st->hot == HIT_POWER ? HEX(0xFFE08A) : k[LC_TEXT]);
    const char *hint1 = "After you log on, you can add or change accounts.", *hint2 = "Just go to Control Panel and click User Accounts.";
    if (W >= 760) {
        draw_text(c, FONT_UI, W - text_width(FONT_UI, hint1) - 26, H - 50, hint1, k[LC_TEXT]);
        draw_text(c, FONT_UI, W - text_width(FONT_UI, hint2) - 26, H - 35, hint2, k[LC_TEXT]);
    }
    if (st->notice) draw_text(c, FONT_UI_BOLD, 30, H - CLASSIC_BAR - 26, st->notice, HEX(0xFFD070));
}

/* ---------------- shared pieces for the new layouts ---------------- */
static bool col_is_light(uint32_t col) {
    return C_R(col) * 30 + C_G(col) * 59 + C_B(col) * 11 > 15000;
}
/* a circular button with a vertical gradient and a glass highlight on top */
static void gloss_circle(canvas_t *c, int cx, int cy, int r, uint32_t top, uint32_t bot, bool hot, uint32_t rim) {
    if (hot) { top = lighten(top, 45); bot = lighten(bot, 30); }
    fill_circle(c, cx, cy + 2, r, mix(bot, BLACK, 100));
    for (int dy = -r; dy <= r; dy++) {
        int w = 0, rem = r * r - dy * dy;
        while ((w + 1) * (w + 1) <= rem) w++;
        uint32_t col = mix(top, bot, (dy + r) * 255 / MAX(1, 2 * r));
        hline(c, cx - w, cy + dy, 2 * w + 1, col);
    }
    draw_circle(c, cx, cy, r, rim);
    int hr = r - 3;
    for (int dy = -hr; dy < -hr / 3; dy++) {
        int rem = hr * hr - dy * dy; if (rem <= 0) continue;
        int w = 0; while ((w + 1) * (w + 1) <= rem) w++;
        int a = 110 - (dy + hr) * 110 / MAX(1, hr);
        if (w >= 2) blend_rect(c, cx - w + 2, cy + dy, 2 * w - 3, 1, WHITE, a);
    }
}
/* a glossy white entry field with a coloured border and inner top shadow */
static void glossy_entry(canvas_t *c, rect_t f, int rad, uint32_t border, bool focus, uint32_t accent) {
    if (focus) draw_round_rect(c, f.x - 2, f.y - 2, f.w + 4, f.h + 4, rad + 2, mix(accent, WHITE, 120));
    fill_round_rect(c, f.x, f.y, f.w, f.h, rad, border);
    gradient_round_rect(c, f.x + 1, f.y + 1, f.w - 2, f.h - 2, MAX(1, rad - 1), WHITE, mix(WHITE, accent, 22));
    fill_round_rect_blend(c, f.x + 2, f.y + 1, f.w - 4, 3, 1, mix(border, BLACK, 40), 55);
    fill_round_rect_blend(c, f.x + 3, f.y + 2, f.w - 6, MAX(2, (f.h - 4) / 2), MAX(1, rad - 2), WHITE, 90);
}
static void draw_pw_content(canvas_t *c, rect_t f, const logon_state_t *st, uint32_t fg, uint32_t placeholder_col, int pad, int spacing) {
    int ty = f.y + (f.h - font_height(FONT_UI)) / 2;
    if (!st->pw_len) {
        draw_text(c, FONT_UI, f.x + pad, ty, "Password", placeholder_col);
        if (st->preview || (st->frame / 25) % 2 == 0) vline(c, f.x + pad - 3, f.y + 4, f.h - 8, fg);
        return;
    }
    int maxn = MAX(1, (f.w - pad * 2 - 6) / MAX(spacing, 1));
    int n = MIN(st->pw_len, maxn);
    int x = f.x + pad + 2;
    for (int i = 0; i < n; i++, x += spacing) fill_circle(c, x, f.y + f.h / 2, 2, fg);
    if (st->preview || (st->frame / 25) % 2 == 0) fill_rect(c, x - 2, f.y + 4, 1, f.h - 8, fg);
}
static void draw_right_arrow(canvas_t *c, int cx, int cy, int h, uint32_t col) {
    int sw = MAX(2, h / 2), x0 = cx - h / 2;
    fill_rect(c, x0, cy - MAX(1, h / 5), sw, MAX(2, (h * 2) / 5), col);
    int tx = x0 + sw;
    for (int i = 0; i < h / 2; i++) fill_rect(c, tx + i, cy - (h / 2 - i), 1, 2 * (h / 2 - i) + 1, col);
}
static void draw_double_left(canvas_t *c, int cx, int cy, int h, uint32_t col) {
    int half = MAX(2, h / 2), tip0 = cx - half - 1;
    for (int k = 0; k < 2; k++) {
        int tip = tip0 + k * (half + 1);
        for (int i = 0; i < half; i++) fill_rect(c, tip + i, cy - i, 1, 2 * i + 1, col);
    }
}
static void blue_link(canvas_t *c, const logon_skin_t *s, rect_t r, const char *label, bool hot) {
    int tx = r.x + 7, ty = r.y + (r.h - font_height(FONT_UI_BOLD)) / 2;
    if (hot) {
        gradient_round_rect(c, r.x, r.y, r.w, r.h, r.h / 2, s->col[LC_BUTTON_TOP], s->col[LC_BUTTON_BOTTOM]);
        draw_text(c, FONT_UI_BOLD, tx, ty, label, s->col[LC_BUTTON_TEXT]);
    } else draw_text(c, FONT_UI_BOLD, tx, ty, label, s->col[LC_TEXT]);
}

/* ---------------- the Aurora welcome layout ---------------- */
static void aurora_render(canvas_t *c, const logon_skin_t *s, logon_state_t *st) {
    int W = c->w, H = c->h;
    const uint32_t *k = s->col;
    logon_background(c, s);

    int pic = MIN(140, W * 14 / 100);
    if (pic < 56) pic = 56;
    int px = (W - pic) / 2, py = H * 27 / 100;
    int rim = MAX(4, pic / 18), inner = pic - rim * 2;
    /* glossy glass user picture frame */
    fill_round_rect_blend(c, px + 3, py + 4, pic, pic, 12, BLACK, 90);
    fill_round_rect(c, px, py, pic, pic, 12, mix(k[LC_GLOW2], WHITE, 130));
    gradient_round_rect(c, px + 1, py + 1, pic - 2, pic - 2, 11,
                        mix(k[LC_GLOW1], WHITE, 190), mix(k[LC_GLOW2], WHITE, 70));
    draw_round_rect(c, px, py, pic, pic, 12, mix(WHITE, k[LC_GLOW2], 60));
    fill_round_rect_blend(c, px + rim - 1, py + rim - 1, inner + 2, inner + 2, 4, mix(k[LC_BG_BOTTOM], WHITE, 90), 190);
    draw_user_picture(c, user_picture, inner, px + rim, py + rim);
    fill_round_rect_blend(c, px + rim, py + rim, inner, MAX(8, inner / 5), 3, WHITE, 65);
    fill_round_rect_blend(c, px + 5, py + 2, pic - 10, MAX(4, rim - 2), 4, WHITE, 140);
    draw_round_rect(c, px + rim - 1, py + rim - 1, inner + 2, inner + 2, 4, mix(WHITE, k[LC_GLOW2], 80));

    /* the user name and password fields */
    int fw = MIN(210, W - 100);
    if (fw < 100) fw = MAX(80, W - 40);
    int fh = 26, fx = (W - fw) / 2;
    int uy = py + pic + 20, pyf = uy + fh + 10;
    rect_t uf = R(fx, uy, fw, fh), pf = R(fx, pyf, fw, fh);
    st->hit[HIT_USER] = R(MIN(px, fx), py, MAX(pic, fw), uy + fh - py);
    st->hit[HIT_PW] = pf;
    uint32_t field_border = mix(k[LC_GLOW3], k[LC_PANEL_TEXT], 110);
    uint32_t ph_col = mix(k[LC_PANEL_TEXT], k[LC_PANEL_TOP], 145);
    glossy_entry(c, uf, 4, field_border, false, k[LC_GLOW3]);
    if (user_name[0]) draw_text_ellipsis(c, FONT_UI, uf.x + 8, uf.y + (uf.h - font_height(FONT_UI)) / 2, uf.w - 16, user_name, k[LC_PANEL_TEXT]);
    else draw_text(c, FONT_UI, uf.x + 8, uf.y + (uf.h - font_height(FONT_UI)) / 2, "User name", ph_col);
    glossy_entry(c, pf, 4, k[LC_GLOW3], true, k[LC_GLOW3]);
    draw_pw_content(c, pf, st, k[LC_PANEL_TEXT], ph_col, 8, 8);

    /* circular blue arrow button to the right of the password field */
    int acx = fx + fw + 27, acy = pyf + fh / 2;
    st->hit[HIT_SIGNIN] = R(acx - 15, acy - 15, 30, 30);
    gloss_circle(c, acx, acy, 13, mix(k[LC_GLOW3], WHITE, 130), k[LC_GLOW3], st->hot == HIT_SIGNIN,
                 mix(k[LC_GLOW3], WHITE, 70));
    draw_right_arrow(c, acx + 1, acy, 10, WHITE);

    /* no bottom banner: the controls and branding float over the background */
    int cyb = H - 30;

    /* ease of access button, bottom left */
    int bs = 32, bx = 18, by = cyb - bs / 2;
    if (s->show_help) {
        st->hit[HIT_HELP] = R(bx, by, bs, bs);
        bool hot = st->hot == HIT_HELP || st->help;
        fill_round_rect_blend(c, bx + 1, by + 2, bs, bs, 6, BLACK, 60);
        fill_round_rect(c, bx, by, bs, bs, 6, mix(k[LC_GLOW2], WHITE, 150));
        gradient_round_rect(c, bx + 1, by + 1, bs - 2, bs - 2, 5,
                            hot ? mix(k[LC_GLOW2], WHITE, 190) : mix(k[LC_GLOW2], WHITE, 110),
                            mix(k[LC_GLOW3], k[LC_BG_BOTTOM], 80));
        fill_round_rect_blend(c, bx + 3, by + 2, bs - 6, 10, 3, WHITE, 90);
        int cx0 = bx + bs / 2, cy0 = by + bs / 2;
        fill_circle(c, cx0, cy0 - 7, 2, WHITE);
        fill_rect(c, cx0 - 1, cy0 - 4, 3, 9, WHITE);
        fill_rect(c, cx0 - 6, cy0 - 3, 13, 2, WHITE);
        draw_thick_line(c, cx0, cy0 + 5, cx0 - 4, cy0 + 10, 2, WHITE);
        draw_thick_line(c, cx0, cy0 + 5, cx0 + 4, cy0 + 10, 2, WHITE);
    }

    /* small WRLD globe and title centred near the bottom */
    int gs = 28;
    int tw = s->title[0] ? text_width(FONT_UI_BOLD, s->title) : 0;
    int sw = s->subtitle[0] ? text_width(FONT_UI, s->subtitle) : 0;
    int total = gs + (tw ? 10 + tw : 0) + (sw ? 12 + sw : 0);
    int cx0 = (W - total) / 2;
    draw_icon(c, ICON_LOGO, gs, cx0, cyb - gs / 2);
    int tx = cx0 + gs;
    uint32_t shadow = mix(k[LC_BG_BOTTOM], BLACK, 140);
    if (tw) {
        tx += 10;
        draw_text(c, FONT_UI_BOLD, tx + 1, cyb - font_height(FONT_UI_BOLD) / 2 + 1, s->title, shadow);
        draw_text(c, FONT_UI_BOLD, tx, cyb - font_height(FONT_UI_BOLD) / 2, s->title, WHITE);
        tx += tw;
    }
    if (sw) {
        tx += 12;
        draw_text(c, FONT_UI, tx, cyb - font_height(FONT_UI) / 2, s->subtitle, mix(WHITE, k[LC_SUBTEXT], 100));
    }

    /* glossy red/orange power button, bottom right */
    int pbw = 38, pbh = 24, pbx = W - 18 - pbw, pby = cyb - pbh / 2;
    st->hit[HIT_POWER] = R(pbx - 4, pby - 4, pbw + 8, pbh + 8);
    bool ph = st->hot == HIT_POWER;
    uint32_t ptop = lighten(k[LC_ACCENT], ph ? 110 : 70), pbot = ph ? k[LC_ACCENT] : darken(k[LC_ACCENT], 25);
    fill_round_rect_blend(c, pbx + 1, pby + 2, pbw, pbh, 5, BLACK, 70);
    fill_round_rect(c, pbx, pby, pbw, pbh, 5, lighten(k[LC_ACCENT], 125));
    gradient_round_rect(c, pbx + 1, pby + 1, pbw - 2, pbh - 2, 4, ptop, pbot);
    fill_round_rect_blend(c, pbx + 3, pby + 2, pbw - 6, 8, 3, WHITE, 75);
    power_glyph(c, pbx + pbw / 2, pby + pbh / 2 + 1, WHITE, mix(ptop, pbot, 128));

    /* errors, notices and the signing-in indicator under the fields */
    int ey = pyf + fh + 14;
    if (st->logging_in) {
        static const char *const base = "Logging on";
        int nd = (st->frame / 6) % 4, p = 0;
        char msg[32];
        for (const char *q = base; *q && p < (int)sizeof msg - 5; q++) msg[p++] = *q;
        for (int i = 0; i < nd; i++) msg[p++] = '.';
        msg[p] = 0;
        draw_text_centered(c, FONT_UI_BOLD, R(0, ey, W, 18), msg, WHITE);
        ey += 18;
    }
    if (st->bad_pw) {
        draw_text_centered(c, FONT_UI_BOLD, R(0, ey, W, 18), "The user name or password is incorrect.", HEX(0xFFF0A0));
        ey += 18;
    }
    if (st->notice) draw_text_centered(c, FONT_UI_BOLD, R(0, ey, W, 18), st->notice, HEX(0xFFF0A0));

    if (st->help && s->show_help) help_panel(c, s, st, W - 318, 38);
}

/* ---------------- the Blue welcome layout ---------------- */
static void blue_render(canvas_t *c, const logon_skin_t *s, logon_state_t *st) {
    int W = c->w, H = c->h;
    const uint32_t *k = s->col;
    logon_background(c, s);
    bool pwrow = st->selected && user_password[0];
    bool has_msg = st->bad_pw || (st->notice && st->notice[0]);
    int pw = MIN(360, W - 80);
    if (pw < 200) pw = MAX(160, W - 30);
    int ph = 230 + (pwrow ? 42 : 0) + (has_msg ? 20 : 0);
    int px = (W - pw) / 2;
    int py = H * 30 / 100;
    if (py + ph > H - 16) py = MAX(8, H - 16 - ph);

    if (s->show_globe) {
        int gy = py - 92;
        if (gy < 4) gy = 4;
        draw_globe(c, (W - 64) / 2, gy, 64, -36 + st->frame * 2);
    }

    /* blue glass panel with gloss and soft shadow */
    fill_round_rect_blend(c, px + 4, py + 6, pw, ph, 10, BLACK, 90);
    fill_round_rect_blend(c, px + 2, py + 3, pw, ph, 10, BLACK, 60);
    fill_round_rect(c, px, py, pw, ph, 10, mix(k[LC_GLOW3], WHITE, 165));
    gradient_round_rect(c, px + 1, py + 1, pw - 2, ph - 2, 9, k[LC_PANEL_TOP], k[LC_PANEL_BOTTOM]);
    fill_round_rect_blend(c, px + 2, py + 2, pw - 4, ph / 3, 8, WHITE, 36);
    fill_round_rect_blend(c, px + 2, py + 2, pw - 4, ph / 6, 7, WHITE, 42);
    hline(c, px + 12, py + 1, pw - 24, mix(k[LC_PANEL_TOP], WHITE, 130));
    draw_round_rect(c, px, py, pw, ph, 10, mix(k[LC_GLOW3], WHITE, 120));

    /* heading */
    const char *title = s->title[0] ? s->title : "Please log on to THE WRLD OS";
    int tf = FONT_LARGE_BOLD;
    int tw = text_width(tf, title);
    int ty = py + 13;
    if (tw > pw - 24) draw_text_ellipsis(c, tf, px + 12, ty, pw - 24, title, WHITE);
    else {
        int tx = px + (pw - tw) / 2;
        draw_text(c, tf, tx + 1, ty + 1, title, mix(k[LC_PANEL_BOTTOM], BLACK, 80));
        draw_text(c, tf, tx, ty, title, WHITE);
    }

    /* white inner account list box */
    rect_t lb = R(px + 21, py + 44, pw - 42, 150);
    fill_round_rect_blend(c, lb.x + 1, lb.y + 2, lb.w, lb.h, 6, BLACK, 35);
    fill_round_rect(c, lb.x, lb.y, lb.w, lb.h, 6, mix(k[LC_PANEL_BOTTOM], HEX(0x102A4A), 130));
    gradient_round_rect(c, lb.x + 1, lb.y + 1, lb.w - 2, lb.h - 2, 5, WHITE, mix(WHITE, k[LC_GLOW3], 26));

    /* the single account row */
    rect_t row = R(lb.x + 4, lb.y + 6, lb.w - 8, 68);
    bool hot = st->hot == HIT_USER;
    if (st->selected) fill_round_rect_blend(c, row.x, row.y, row.w, row.h, 5, k[LC_GLOW3], 50);
    else if (hot) fill_round_rect_blend(c, row.x, row.y, row.w, row.h, 5, k[LC_GLOW3], 30);
    st->hit[HIT_USER] = row;
    int pic = 52, rim = 4, fs = pic + rim * 2;
    int fx0 = row.x + 10, fy0 = row.y + (row.h - fs) / 2;
    fill_round_rect_blend(c, fx0 + 2, fy0 + 3, fs, fs, 4, BLACK, 55);
    fill_round_rect(c, fx0, fy0, fs, fs, 4, mix(k[LC_PANEL_BOTTOM], HEX(0x102A4A), 90));
    gradient_round_rect(c, fx0 + 1, fy0 + 1, fs - 2, fs - 2, 3, WHITE, mix(WHITE, k[LC_PANEL_BOTTOM], 100));
    draw_user_picture(c, user_picture, pic, fx0 + rim, fy0 + rim);
    uint32_t ink = col_is_light(k[LC_PANEL_TEXT]) ? HEX(0x102A4A) : k[LC_PANEL_TEXT];
    uint32_t subc = mix(ink, k[LC_PANEL_BOTTOM], 100);
    int tx0 = fx0 + fs + 14;
    int maxw = lb.x + lb.w - 12 - tx0;
    int ty0 = row.y + 14;
    draw_text_ellipsis(c, FONT_LARGE_BOLD, tx0, ty0, maxw, user_name[0] ? user_name : "User", ink);
    const char *sub;
    if (user_password[0] && !st->selected) sub = "Password protected";
    else if (!user_password[0]) sub = "Click to log on";
    else sub = "1 program running.";
    draw_text_ellipsis(c, FONT_UI, tx0, ty0 + 26, maxw, sub, subc);

    /* password row when the account is selected and password protected */
    if (pwrow) {
        int ry = lb.y + lb.h + 10;
        draw_text(c, FONT_UI_BOLD, px + 24, ry + (24 - font_height(FONT_UI_BOLD)) / 2, "Password:", WHITE);
        int go_w = 78, field_x = px + 88;
        int field_w = MAX(80, px + pw - 24 - go_w - 12 - field_x);
        rect_t pf = R(field_x, ry, field_w, 24);
        st->hit[HIT_PW] = pf;
        glossy_entry(c, pf, 5, mix(k[LC_GLOW3], k[LC_PANEL_TEXT], 90), true, k[LC_GLOW3]);
        draw_pw_content(c, pf, st, ink, mix(ink, k[LC_PANEL_BOTTOM], 120), 7, 8);
        rect_t go = R(px + pw - 24 - go_w, ry, go_w, 24);
        st->hit[HIT_SIGNIN] = go;
        bool gh = st->hot == HIT_SIGNIN;
        uint32_t gtop = gh ? lighten(k[LC_BUTTON_TOP], 25) : k[LC_BUTTON_TOP];
        uint32_t gbot = gh ? mix(k[LC_BUTTON_BOTTOM], WHITE, 50) : k[LC_BUTTON_BOTTOM];
        fill_round_rect_blend(c, go.x + 1, go.y + 2, go.w, go.h, 12, BLACK, 55);
        fill_round_rect(c, go.x, go.y, go.w, go.h, 12, mix(k[LC_BUTTON_BOTTOM], WHITE, 100));
        gradient_round_rect(c, go.x + 1, go.y + 1, go.w - 2, go.h - 2, 11, gtop, gbot);
        fill_round_rect_blend(c, go.x + 4, go.y + 2, go.w - 8, 8, 4, WHITE, 90);
        const char *gl = "Log on";
        draw_text(c, FONT_UI_BOLD, go.x + (go.w - text_width(FONT_UI_BOLD, gl)) / 2,
                  go.y + (go.h - font_height(FONT_UI_BOLD)) / 2, gl, k[LC_BUTTON_TEXT]);
    }

    /* error or notice on the glass panel just above the footer */
    if (has_msg) {
        const char *msg = st->bad_pw ? "The user name or password is incorrect." : st->notice;
        int my = pwrow ? lb.y + lb.h + 38 : lb.y + lb.h + 7;
        draw_text_centered(c, FONT_UI_BOLD, R(px + 10, my, pw - 20, 16), msg, st->bad_pw ? HEX(0xFFE08A) : WHITE);
    }

    /* footer links */
    const char *shut = "Shut down >", *cancel = "Cancel";
    int fy = py + ph - 28;
    int stw = text_width(FONT_UI_BOLD, shut), ctw = text_width(FONT_UI_BOLD, cancel);
    st->hit[HIT_POWER] = R(px + 14, fy - 1, stw + 14, 22);
    st->hit[HIT_CANCEL] = R(px + pw - 14 - ctw - 14, fy - 1, ctw + 14, 22);
    blue_link(c, s, st->hit[HIT_POWER], shut, st->hot == HIT_POWER);
    blue_link(c, s, st->hit[HIT_CANCEL], cancel, st->hot == HIT_CANCEL);

    if (st->help && s->show_help) help_panel(c, s, st, W - 318, 38);
}

/* ---------------- the Galaxy welcome layout ---------------- */
static void galaxy_render(canvas_t *c, const logon_skin_t *s, logon_state_t *st) {
    int W = c->w, H = c->h;
    const uint32_t *k = s->col;
    uint32_t ink = k[LC_PANEL_TEXT];
    logon_background(c, s);

    int pw = MIN(470, W - 80), ph = MIN(390, H - 120);
    if (pw < 260) pw = MAX(200, W - 20);
    if (ph < 300) ph = MAX(240, H - 20);
    int px = (W - pw) / 2, py = MAX(32, (H - ph) / 2 - 10);

    /* light silver panel with border and soft shadow */
    fill_round_rect_blend(c, px + 4, py + 6, pw, ph, 6, BLACK, 100);
    fill_round_rect_blend(c, px + 2, py + 3, pw, ph, 6, BLACK, 70);
    fill_round_rect(c, px, py, pw, ph, 6, HEX(0xB9BDC7));
    gradient_round_rect(c, px + 1, py + 1, pw - 2, ph - 2, 5, k[LC_PANEL_TOP], k[LC_PANEL_BOTTOM]);
    fill_round_rect_blend(c, px + 2, py + 2, pw - 4, 22, 4, WHITE, 80);
    hline(c, px + 8, py + 1, pw - 16, WHITE);

    /* top: globe, title, subtitle */
    if (s->show_globe) draw_globe(c, (W - 64) / 2, py + 12, 64, -36 + st->frame * 2);
    int title_y = py + (s->show_globe ? 72 : 16);
    const char *title = s->title[0] ? s->title : "THE WRLD OS";
    int tw = text_width(FONT_XL, title);
    if (tw > pw - 30) draw_text_ellipsis(c, FONT_XL, px + 15, title_y, pw - 30, title, ink);
    else draw_text(c, FONT_XL, px + (pw - tw) / 2, title_y, title, ink);
    int sub_y = title_y + font_height(FONT_XL) + 1;
    char sub[96];
    if (s->subtitle[0]) snprintf(sub, sizeof sub, "%s", s->subtitle);
    else snprintf(sub, sizeof sub, "%s's WRLD OS", user_name[0] ? user_name : "User");
    uint32_t sub_grey = mix(ink, WHITE, 150);
    int sw = text_width(FONT_UI, sub);
    if (sw > pw - 30) draw_text_ellipsis(c, FONT_UI, px + 15, sub_y, pw - 30, sub, sub_grey);
    else draw_text(c, FONT_UI, px + (pw - sw) / 2, sub_y, sub, sub_grey);

    /* inner pale grey user box */
    int ub_w = pw - 90, ub_h = 114;
    int ub_x = (W - ub_w) / 2;
    int ub_y = sub_y + font_height(FONT_UI) + 6;
    int cy = py + ph - 76;
    if (ub_y + ub_h > cy - 44) ub_y = MAX(py + 8, cy - 44 - ub_h);
    fill_round_rect_blend(c, ub_x + 1, ub_y + 2, ub_w, ub_h, 6, BLACK, 28);
    fill_round_rect(c, ub_x, ub_y, ub_w, ub_h, 6, HEX(0xC2C6CE));
    gradient_round_rect(c, ub_x + 1, ub_y + 1, ub_w - 2, ub_h - 2, 5, HEX(0xF8F8FA), HEX(0xEBEBEF));

    int asz = 52, ax = ub_x + 22, ay = ub_y + 16;
    fill_round_rect_blend(c, ax + 2, ay + 3, asz, asz, 3, BLACK, 65);
    fill_round_rect(c, ax - 1, ay - 1, asz + 2, asz + 2, 3, HEX(0xC8CCD4));
    draw_user_picture(c, user_picture, asz, ax, ay);
    int nx = ax + asz + 16, nw = MAX(40, ub_x + ub_w - 16 - nx);
    draw_text_ellipsis(c, FONT_LARGE_BOLD, nx, ub_y + 18, nw, user_name[0] ? user_name : "User", ink);

    int fwid = MIN(170, MAX(110, ub_w / 2));
    rect_t pf = R(ub_x + ub_w - 20 - fwid, ub_y + 68, fwid, 24);
    int lw = text_width(FONT_UI, "Password:");
    draw_text(c, FONT_UI, pf.x - 10 - lw, pf.y + (pf.h - font_height(FONT_UI)) / 2, "Password:", ink);
    /* glowing blue focus outline */
    draw_round_rect(c, pf.x - 3, pf.y - 3, pf.w + 6, pf.h + 6, 8, mix(k[LC_ACCENT], WHITE, 150));
    draw_round_rect(c, pf.x - 2, pf.y - 2, pf.w + 4, pf.h + 4, 7, mix(k[LC_ACCENT], WHITE, 80));
    fill_round_rect(c, pf.x, pf.y, pf.w, pf.h, 5, k[LC_ACCENT]);
    gradient_round_rect(c, pf.x + 1, pf.y + 1, pf.w - 2, pf.h - 2, 4, WHITE, mix(WHITE, k[LC_ACCENT], 14));
    fill_round_rect_blend(c, pf.x + 2, pf.y + 1, pf.w - 4, 3, 1, mix(k[LC_ACCENT], BLACK, 70), 40);
    st->hit[HIT_PW] = R(pf.x - 3, pf.y - 3, pf.w + 6, pf.h + 6);
    draw_pw_content(c, pf, st, ink, HEX(0x9A9AA2), 8, 8);
    st->hit[HIT_USER] = R(ub_x + 8, ub_y + 6, ub_w - 16, 54);

    /* hint balloon / error / notice just below the user box */
    const char *hint = settings_get("password_hint");
    char hb[192];
    const char *msg = NULL;
    uint32_t mcol = ink;
    bool balloon = false;
    if (st->hint) {
        snprintf(hb, sizeof hb, "Password hint: %s", hint && hint[0] ? hint : "(none was set for this account)");
        msg = hb; balloon = true;
    } else if (st->bad_pw) {
        msg = "The password you entered is incorrect. Please try again.";
        mcol = HEX(0xA02828);
    } else if (st->notice && st->notice[0]) {
        msg = st->notice;
        mcol = ink;
    }
    int my = ub_y + ub_h + 4;
    if (my + 18 > cy - 22 - 2) my = cy - 22 - 20;
    if (msg) {
        int mw = text_width(FONT_SMALL, msg);
        if (balloon) {
            int bw2 = MIN(ub_w, mw + 18), bx2 = (W - bw2) / 2, bh2 = 18;
            fill_round_rect_blend(c, bx2 + 1, my + 2, bw2, bh2, 5, BLACK, 40);
            fill_round_rect(c, bx2, my, bw2, bh2, 5, HEX(0xB8BCC4));
            fill_round_rect(c, bx2 + 1, my + 1, bw2 - 2, bh2 - 2, 4, HEX(0xFFFFE8));
            draw_text_ellipsis(c, FONT_SMALL, bx2 + 8, my + (bh2 - font_height(FONT_SMALL)) / 2, bw2 - 16, msg, HEX(0x333338));
        } else if (mw > pw - 24) draw_text_ellipsis(c, FONT_SMALL, px + 12, my + 2, pw - 24, msg, mcol);
        else draw_text(c, FONT_SMALL, (W - mw) / 2, my + 2, msg, mcol);
    }

    /* three round buttons along the bottom of the panel */
    int br = 21, bw = 44;
    int gap = (ub_w - 3 * bw) / 4;
    if (gap < 8) gap = 8;
    int step = bw + gap;
    int c0 = ub_x + gap + bw / 2, c1 = c0 + step, c2 = c1 + step;
    const char *l0 = "Back", *l1 = "Forgot Password", *l2 = "Log In";
    int tw0 = text_width(FONT_SMALL, l0), tw1 = text_width(FONT_SMALL, l1), tw2 = text_width(FONT_SMALL, l2);
    bool h0 = st->hot == HIT_CANCEL, h1 = st->hot == HIT_HINT, h2 = st->hot == HIT_SIGNIN;
    gloss_circle(c, c0, cy, br, HEX(0xF7F8FA), HEX(0xCFD3DB), h0, HEX(0x9EA4AE));
    draw_double_left(c, c0, cy, 12, h0 ? HEX(0x1A1A1E) : HEX(0x50545C));
    gloss_circle(c, c1, cy, br, HEX(0xF7F8FA), HEX(0xCFD3DB), h1, HEX(0x9EA4AE));
    int qw = text_width(FONT_LARGE_BOLD, "?"), qh = font_height(FONT_LARGE_BOLD);
    draw_text(c, FONT_LARGE_BOLD, c1 - qw / 2, cy - qh / 2, "?", h1 ? HEX(0x1A1A1E) : HEX(0x40444C));
    gloss_circle(c, c2, cy, br, mix(k[LC_ACCENT], WHITE, 130), k[LC_ACCENT], h2, darken(k[LC_ACCENT], 70));
    draw_right_arrow(c, c2, cy, 12, WHITE);
    int ly = cy + br + 5;
    uint32_t lc0 = h0 ? mix(ink, k[LC_ACCENT], 180) : ink;
    uint32_t lc1 = h1 ? mix(ink, k[LC_ACCENT], 180) : ink;
    uint32_t lc2 = h2 ? mix(ink, k[LC_ACCENT], 180) : ink;
    draw_text(c, FONT_SMALL, c0 - tw0 / 2, ly, l0, lc0);
    draw_text(c, FONT_SMALL, c1 - tw1 / 2, ly, l1, lc1);
    draw_text(c, FONT_SMALL, c2 - tw2 / 2, ly, l2, lc2);
    int maxhw = MAX(24, step / 2 - 1);
    int hh = (br + 3) + (br + 5) + font_height(FONT_SMALL) + 4;
    int hy = cy - br - 3;
    int hw0 = MIN(maxhw, MAX(br + 4, tw0 / 2 + 8));
    int hw1 = MIN(maxhw, MAX(br + 4, tw1 / 2 + 8));
    int hw2 = MIN(maxhw, MAX(br + 4, tw2 / 2 + 8));
    st->hit[HIT_CANCEL] = R(c0 - hw0, hy, 2 * hw0, hh);
    st->hit[HIT_HINT] = R(c1 - hw1, hy, 2 * hw1, hh);
    st->hit[HIT_SIGNIN] = R(c2 - hw2, hy, 2 * hw2, hh);

    /* subtle Power Off link at the top right of the screen */
    const char *po = "Power Off";
    int powf = FONT_UI_BOLD;
    int poww = text_width(powf, po), pox = W - 18 - poww, poy = 12;
    st->hit[HIT_POWER] = R(pox - 28, 6, poww + 40, 26);
    bool pow_hot = st->hot == HIT_POWER;
    uint32_t pc = pow_hot ? WHITE : mix(WHITE, k[LC_BG_BOTTOM], 90);
    int icx = pox - 16, icy = poy + font_height(powf) / 2;
    power_glyph(c, icx, icy + 1, pc, get_pixel(c, icx, icy - 4));
    draw_text(c, powf, pox, poy, po, pc);
    if (pow_hot) underline(c, powf, pox, poy, po, -1, pc);

    if (st->help && s->show_help) help_panel(c, s, st, W - 318, 38);
}

void logon_render(canvas_t *c, const logon_skin_t *s, logon_state_t *st) {
    for (int i = 0; i < HIT_COUNT; i++) st->hit[i] = R(0, 0, 0, 0);
    rect_t old = canvas_push_clip(c, R(0, 0, c->w, c->h));
    if (s->layout == LOGON_LAYOUT_CLASSIC) classic_render(c, s, st);
    else if (s->layout == LOGON_LAYOUT_AURORA) aurora_render(c, s, st);
    else if (s->layout == LOGON_LAYOUT_BLUE) blue_render(c, s, st);
    else if (s->layout == LOGON_LAYOUT_GALAXY) galaxy_render(c, s, st);
    else signin_render(c, s, st);
    c->clip = old;
}

/* ---------------- previews ---------------- */
void canvas_shrink_into(canvas_t *dst, rect_t r, canvas_t *src) {
    if (!src || r.w <= 0 || r.h <= 0) return;
    if (r.w >= src->w || r.h >= src->h) { blit_scaled_alpha(dst, r, src, 255); return; }
    for (int y = 0; y < r.h; y++) {
        int dy = r.y + y;
        if (dy < dst->clip.y || dy >= dst->clip.y + dst->clip.h) continue;
        int sy0 = y * src->h / r.h, sy1 = MAX(sy0 + 1, (y + 1) * src->h / r.h);
        for (int x = 0; x < r.w; x++) {
            int dx = r.x + x;
            if (dx < dst->clip.x || dx >= dst->clip.x + dst->clip.w) continue;
            int sx0 = x * src->w / r.w, sx1 = MAX(sx0 + 1, (x + 1) * src->w / r.w);
            uint32_t rr = 0, gg = 0, bb = 0, n = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                const uint32_t *row = src->px + sy * src->stride;
                for (int sx = sx0; sx < sx1; sx++) { uint32_t p = row[sx]; rr += C_R(p); gg += C_G(p); bb += C_B(p); n++; }
            }
            dst->px[dy * dst->stride + dx] = RGB(rr / n, gg / n, bb / n);
        }
    }
}
static canvas_t *preview_canvas;
void logon_preview(canvas_t *dst, rect_t r, const logon_skin_t *s, int vw, int vh) {
    if (!preview_canvas || preview_canvas->w != vw || preview_canvas->h != vh) {
        if (preview_canvas) canvas_free(preview_canvas);
        preview_canvas = canvas_new(vw, vh);
        if (!preview_canvas) return;
    }
    logon_state_t st; memset(&st, 0, sizeof st);
    st.preview = true;
    st.selected = (s->layout == LOGON_LAYOUT_SIGNIN || s->layout == LOGON_LAYOUT_AURORA || s->layout == LOGON_LAYOUT_GALAXY);
    logon_render(preview_canvas, s, &st);
    canvas_shrink_into(dst, r, preview_canvas);
}
void logon_fullscreen_preview(const logon_skin_t *s) {
    canvas_t *saved = canvas_new(SCREEN_W, SCREEN_H);
    if (!saved) return;
    memcpy(saved->px, screen.px, (size_t)SCREEN_W * SCREEN_H * 4);
    logon_state_t st; memset(&st, 0, sizeof st);
    st.preview = true;
    st.selected = (s->layout == LOGON_LAYOUT_SIGNIN || s->layout == LOGON_LAYOUT_AURORA || s->layout == LOGON_LAYOUT_GALAXY);
    mouse_state_t ms; key_event_t ke;
    while (keyboard_poll(&ke)) {}
    int prev = 1;
    bool redraw = true;
    for (;;) {
        gui_heartbeat = timer_ticks();
        if (redraw) {
            logon_render(&screen, s, &st);
            const char *m = "Preview - click or press any key to return";
            int tw = text_width(FONT_UI_BOLD, m);
            fill_round_rect_blend(&screen, (SCREEN_W - tw) / 2 - 12, SCREEN_H - 112, tw + 24, 26, 13, BLACK, 140);
            draw_text(&screen, FONT_UI_BOLD, (SCREEN_W - tw) / 2, SCREEN_H - 106, m, WHITE);
            gfx_present(CURSOR_ARROW, wm_mouse_x, wm_mouse_y);
            redraw = false;
        }
        bool done = false;
        while (keyboard_poll(&ke)) if (ke.pressed) done = true;
        if (mouse_poll(&ms)) {
            wm_mouse_x = ms.x; wm_mouse_y = ms.y;
            if ((ms.buttons & 1) && !(prev & 1)) done = true;
            prev = ms.buttons;
            int nh = HIT_NONE;
            for (int i = HIT_COUNT - 1; i > HIT_NONE; i--) if (st.hit[i].w && pt_in(st.hit[i], ms.x, ms.y)) { nh = i; break; }
            if (nh != st.hot) { st.hot = nh; redraw = true; } else gfx_move_cursor(CURSOR_ARROW, ms.x, ms.y);
        }
        if (done) break;
        task_yield(); hlt();
    }
    memcpy(screen.px, saved->px, (size_t)SCREEN_W * SCREEN_H * 4);
    canvas_free(saved);
    logon_backgrounds_release();
    wm_redraw_all();
}

/* The welcome screen and the skin previews do not need their decoded backgrounds,
 * preview canvas or divider after they close. Kept here with the cache so logon.c
 * and the skin apps do not own theme data. */
void logon_backgrounds_release(void) {
    for (int i = 0; i < 3; i++) {
        canvas_free(bgc[i].c); bgc[i].c = NULL; bgc[i].key = 0;
    }
    bgc_next = 0;
    if (preview_canvas) { canvas_free(preview_canvas); preview_canvas = NULL; }
    if (divider_img) { canvas_free(divider_img); divider_img = NULL; }
    divider_tried = false;
}

